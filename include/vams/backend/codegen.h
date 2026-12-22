// The LLVM back end. AMIR goes straight into LLVM IR in memory (through LLVM's C API),
// is optimised and turned into machine code in the same process; there is no
// intermediate text. One codegen unit (a group of modules) is one LLVM module in its
// own LLVMContext, so units are compiled on separate threads.
//
// For every analog module the back end emits (ABI: runtime/vams_model.h):
//   <name>_setup       parameter- and temperature-only values, computed once, cached
//   <name>_eval_nodes  one instance in the form a circuit simulator's matrix needs (the
//                      node form): a residual per node (current, charge) and a sparse
//                      Jacobian; packed vector math where planPacks() found packs
//   <name>_eval_nodes_resist  the resistive slice of it (what a DC iteration needs)
//   <name>_eval_nodes_batch   many instances; every operation is a full-width vector, one
//                      instance per lane (math functions call the vector math library)
//   vams_model_<name>  the descriptor
// and only with --branch-form (or for a module that has no node form yet) the older
// per-contribution kernels, which the tests compare with the interpreter's trace:
//   <name>_eval        one value per contribution, dense Jacobian tables, ddt in / Q out
//   <name>_eval_batch  the same for many instances
// With --emit=osdi the same kernels are published through an OSDI 0.4 descriptor
// (src/backend/osdi.cpp, runtime/osdi_0_4.h).
// For every module with digital processes, compiled the way Verilator does it (a
// flat state array and a statically scheduled eval, not an event queue over a netlist):
//   <name>_dinit        zero the state, run `initial`
//   <name>_deval        settle combinational logic, run clocked processes, commit `<=`
//   <name>_deval_batch  the same for many instances, one instance per SIMD lane
// Both parts share the descriptor, the codegen units, the optimisation pipeline and the
// link step: one library serves the analog and the digital side of a simulator.
#pragma once
#include <array>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "vams/ir/amir.h"
#include "vams/ir/dmir.h"

namespace vams {

// Osdi: an OSDI 0.4 shared library (for ngspice). Rtlil: Yosys RTLIL text for a
// digital-only design (written by src/backend/rtlil.cpp, not through LLVM).
enum class EmitKind : uint8_t { None, Executable, StaticLib, SharedLib, Osdi, Rtlil };

struct CodegenOptions {
  int optLevel = 2;              // -O0 .. -O3: LLVM's pipeline on top of the AMIR passes
  std::string cpu = "native";    // --target-cpu: native, x86-64, x86-64-v2/-v3/-v4, or an LLVM CPU name
  unsigned vectorWidth = 0;      // --vector-width: doubles per vector; 0 = the widest the CPU has
  bool fastMath = false;         // --fast-math
  bool vectorMath = true;        // --no-vector-math: do not call libmvec from vector code
  PackMode pack = PackMode::Profitable;   // --pack=off|profitable|all
  bool freezeParams = false;     // --freeze-params
  unsigned units = 0;            // --codegen-units: 0 = 16 (fixed, so the output does not depend on -j)
  std::string linker = "cc";     // --linker: the driver used to link executables and shared libraries
  std::string archiver = "ar";   // --ar
  std::string runtimeDir;        // where libvamsrt.a and libvamsosdi.a are; empty = next to the compiler
  EmitKind emit = EmitKind::None;   // set by the driver: an OSDI library hides every symbol but OSDI's own
  bool branchForm = false;       // --branch-form: also generate eval and eval_batch, the per-contribution kernels
  bool cycleModel = false;       // --cycle-model: `--emit=exe/shared/lib` of Verilog build the two-state cycle model of DMIR (RTLIL co-simulation)
  bool pointKernel = false;      // --point-kernel: also generate eval_point (always generated for an executable)
  // --small-signal: also generate eval_small_signal (vams_contract.small_signal: an ac
  // analysis with every operator's frequency response); the driver sets it for an executable
  // or a --testbench-device library whose testbench has a small-signal analysis.
  bool smallSignal = false;
  bool skipSysTasks = false;     // --skip-systasks: compile a module's numbers and leave its system tasks out (tests)
  bool osdiCalcAll = false;      // --osdi-calc=all: an OSDI eval computes everything whatever CALC_* flags it is given
  bool testbenchDevice = false;  // --testbench-device: a library (--emit=shared|lib|osdi) of the source's top module as its `//!`
                                 // testbench sees it (structural `//! param` values, every analog module, contributions or not),
                                 // for a host that runs that testbench through the library (`./model --device=lib:...`)
};

struct TargetInfo {
  std::string triple, cpu, features, llvmVersion;
  unsigned vectorWidth = 2;      // doubles per vector for batch kernels
  bool avx2 = false, avx512 = false, libmvec = false;
};
std::expected<TargetInfo, std::string> resolveTarget(const CodegenOptions& options);
// Does the target have a vector version of this math built-in at this width?
bool hasVectorMath(const TargetInfo& target, Builtin b, unsigned lanes);

// The node form of a module: what a circuit simulator stamps. A contribution
// `I(p, n) <+ i + ddt(q)` adds +i to the resistive residual of node p and -i to that of
// node n, and +q / -q to their reactive residuals (charges; the simulator
// differentiates). The Jacobian is the list of (row node, column node) pairs that can be
// non-zero, each with a resistive value dI/dV and a reactive value dQ/dV.
//
// `ddt` must sit linearly in a flow contribution for this: value = R + d/dt(Q) with a
// coefficient that does not depend on the bias. `ddt` says how each value depends on
// ddt(); a contribution whose value is Nonlinear cannot be expressed as a node charge
// (it needs an extra unknown per operator), and neither can a potential contribution
// (it needs a branch-current unknown): then `ok` is false and `why` says what is missing.
struct NodeForm {
  enum class Ddt : uint8_t { None, Linear, Nonlinear };
  struct Entry {
    uint32_t row = 0, col = 0;   // net indices: d(residual of row) / d(potential of col)
    bool resist = false, react = false;
    BindingTime resistTime = BindingTime::Const, reactTime = BindingTime::Const;   // latest binding time of the summed terms
  };
  bool ok = false;
  std::string why;                   // when !ok
  std::vector<Ddt> ddt;              // per instruction
  std::vector<Entry> entries;        // sorted by (row, col)
  std::vector<uint8_t> nodeResist, nodeReact;   // per net: does a current / a charge reach it?
  uint32_t resistEntries = 0, reactEntries = 0;
  bool constResist = true, constReact = true;   // no entry of that kind depends on the bias
  uint32_t entry(uint32_t row, uint32_t col) const;   // index into entries, or kNone32
};
// `m` must be a single block (if-converted); `bt` its binding times.
NodeForm planNodeForm(const AmirModule& m, std::span<const BindingTime> bt);

// A module as the back end sees it: if-converted, simplified, annotated.
struct KernelPlan {
  AmirModule m;
  std::vector<BindingTime> bt;
  PackPlan packs;
  NodeForm nodes;
  std::string error;   // verification failure: a compiler bug
};
// --dump=kernel: the node form after the plan (printKernelPlan): entries and binding times.
void printNodeForm(const KernelPlan& k, const StringInterner& strings, std::string& out);
KernelPlan prepareKernel(const AmirModule& m, const CodegenOptions& options, const TargetInfo& target);

// One module to generate code for: its analog part, its digital part, or both.
struct ModelInput {
  const AmirModule* analog = nullptr;    // null without analog contributions
  const DmirModule* digital = nullptr;   // null without digital processes
  // The module's declarations: which nets are ports, parameter types and ranges. AMIR
  // does not carry them; the descriptors do. May be null (then: no ports, real
  // parameters without ranges).
  const HModule* hir = nullptr;
  // Per unknown of the analog part (nets, then branch flows), as the interpreter's device
  // gives them: each unknown's absolute tolerance (its nature's abstol) and nodeset (NaN:
  // none). Empty: 1e-6 for a potential, 1e-12 for a flow, no nodesets.
  std::vector<double> abstol, nodeset;
  // What the device publishes (vams_model ABI 13): ddt$k's tolerances (NaN: none), and the
  // desc/units rows: kind, name, desc, units, with a flag per optional field.
  std::vector<double> ddtAbstol;
  struct Meta {
    std::string kind, name, desc, units;
    bool hasDesc = false, hasUnits = false;
  };
  std::vector<Meta> meta;
  Symbol name() const { return analog ? analog->name : digital->name; }
};

// What the OSDI registry (compileRegistry) needs to know about one module to build its
// OsdiDescriptor: counts and blob offsets. The tables and callbacks themselves are
// symbols `<name>_osdi_*` defined by the module's codegen unit.
struct OsdiModel {
  std::string name;
  uint32_t numNodes = 0, numTerminals = 0, numEntries = 0, numResistEntries = 0, numReactEntries = 0;
  uint32_t numParams = 0;   // parameters of the module (the OSDI table has 2 * numParams + 1 records)
  uint32_t numStates = 0;   // doubles of state (OsdiSimInfo prev_state / next_state): the memory cells, then one per $limit
  uint32_t numCollapsible = 0, numNoise = 0, numOpvars = 0;
  uint32_t limitKinds = 0;  // bit k: a $limit asks for limiting function k (vams_lim_kind)
  uint32_t nodeMappingOffset = 0, jacobianPtrResistOffset = 0, stateIdxOffset = 0, collapsedOffset = 0, instanceSize = 0, modelSize = 0;
  uint32_t boundStepOffset = 0xffffffffu;
};

struct ObjectCode {
  std::string object;   // a relocatable object file, in memory
  std::string ir;       // --dump=llvm / llvm-opt
  std::string error;
  std::string unimplemented;   // the input uses something the back end does not support yet (not a bug)
  std::vector<OsdiModel> osdi; // EmitKind::Osdi: one per model of the unit
  // Further objects of the unit, to be compiled after it (each with its own LLVMContext, so
  // in parallel with everything else): a unit whose large functions were cut into parts
  // compiles the parts as modules of their own (src/backend/llvm_split.cpp). Each returns
  // the object, or sets `error`. Their objects follow `object`, in this order.
  std::vector<std::function<std::string(std::string& error)>> deferred;
};
enum class IrDump : uint8_t { None, Emitted, Optimized };
// Compiles one codegen unit. Thread-safe: every call uses its own LLVMContext.
ObjectCode compileModels(std::span<const ModelInput> models, const StringInterner& strings, const CodegenOptions& options,
                         const TargetInfo& target, IrDump dump, bool wantObject);
// What an executable embeds to run the testbench of its source (vams_testbench,
// runtime/vams_model.h): the driver fills it from the compilation.
struct TestbenchEmbed {
  std::string text, input, title, unsupported, diagnostics;
  std::vector<double> abstol;   // per unknown of the top model: nets, then branch flows
  std::vector<std::array<std::string, 3>> unknownNames;   // per unknown: its name, and its pos and neg as the runner names them
  std::vector<double> nodeset;   // per unknown: its nodeset (LRM 3.6.3.3), NaN: none
  double timeUnit = 1.0, timePrecision = 1.0;   // runTimescale (vams/run/runner.h)
  struct Card {
    std::vector<std::pair<std::string, double>> settings;
    std::vector<double> values;   // every parameter
  };
  std::vector<Card> cards;
  std::vector<std::pair<std::string, std::string>> aliases;   // `aliasparam`: (alias, the parameter or `$mfactor` it sets)
  // A split Verilog-AMS design: the links of the digital half (vams_mixed); its program is
  // the object that defines `vd_mixed_program` (src/backend/digital_exe.cpp).
  struct Mixed {
    bool present = false;
    uint32_t memoryCells = 0;   // the links themselves are in the digital half's image
    std::string model;          // the analog model whose memory cells they name
  } mixed;
};
// The table of all models (vams_models, vams_model_count) and, for executables, vams_top
// and, with a testbench, vams_top_testbench.
// `libraryMixed`: a shared library of a split design also exports its digital half
// (vams_library_mixed, ABI 9).
ObjectCode compileRegistry(std::span<const std::string> modelNames, const std::string& top, const CodegenOptions& options, const TargetInfo& target,
                           const TestbenchEmbed* testbench = nullptr, const TestbenchEmbed::Mixed* libraryMixed = nullptr);
// The same for an OSDI library: OSDI_DESCRIPTORS and the other exported OSDI symbols.
ObjectCode compileOsdiRegistry(std::span<const OsdiModel> models, const CodegenOptions& options, const TargetInfo& target);

// Writes the objects to a temporary directory and produces the output file: `ar` for a
// static library, the C compiler driver for a shared library or an executable (which
// also links libvamsrt.a, the small runtime that provides main).
// `--emit=exe` of a Verilog design (src/backend/digital_exe.cpp): the design compiled to
// a program that prints what `vamsc --run` prints. Returns the driver's exit status.
struct Options;
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
// `--emit=shared|lib` of a Verilog design: one event-driven digital model per top module
// (vams_digital, runtime/vams_model.h ABI 6).
int buildDigitalLibrary(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
// The digital half of a split Verilog-AMS design (src/mixed) in an executable: with analog
// modules, its program object and the links the testbench embeds; without, a program of
// its own (`prefix`: the compiler's diagnostics as `vamsc --run` prints them first).
struct Compilation;
// A shared library of a split design gets the same (`mixed`, exported as vams_library_mixed).
bool addMixedDigital(Compilation& c, const Options& options, const std::string& top, TestbenchEmbed::Mixed& mixed, std::vector<std::string>& objects, std::string& err);
int buildMixedDigitalOnly(Compilation& c, const Options& options, const std::string& prefix, std::string& err);
// `--emit=shared` of a split design without analog modules: the digital half as one
// event-driven digital model (vams_digital) named as the design's top module.
int buildMixedDigitalLibrary(Compilation& c, const Options& options, std::string& err);
bool mixedDigitalOnly(const Compilation& c);    // split, nothing analog
bool mixedWithDigital(const Compilation& c);    // split, with analog modules (the runner runs the digital half, empty or not)

std::expected<void, std::string> linkOutput(EmitKind kind, std::span<const std::string> objects, const std::string& output,
                                            const CodegenOptions& options, const TargetInfo& target);
// lib<stem>.a, lib<stem>.so or <stem>, next to the current directory.
std::string defaultOutputName(EmitKind kind, const std::string& firstInput);

uint32_t contributionCount(const AmirModule& m);

// What the kernels compiled from the control-flow graph (src/backend/cfg_kernel.cpp)
// cannot compile in `m`: the first op that needs the run-time library (an analog
// operator, a function that depends on the simulator's context, a system task unless
// `skipSysTasks`), or empty.
std::string cfgKernelGap(const AmirModule& m, bool skipSysTasks, bool pointForm = false);   // pointForm: what eval_point lacks (it has port and keyed branch flows)
// Do the CFG kernels of `m` call the run-time library (vams_env, runtime/vams_model.h)?
bool cfgNeedsEnv(const AmirModule& m, bool skipSysTasks);
// --dump=kernel for one analog module: the plan (planned kernels) or the CFG kernels' node
// table, and which batch kernel the module gets. Returns what cannot be compiled, or empty.
std::string printKernelDump(const AmirModule& m, const CodegenOptions& options, const TargetInfo& target, const StringInterner& strings, std::string& out);

}  // namespace vams
