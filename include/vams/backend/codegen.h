// The LLVM back end. AMIR goes straight into LLVM IR in memory (through LLVM's C API),
// is optimised and turned into machine code in the same process; there is no
// intermediate text. One codegen unit (a group of modules) is one LLVM module in its
// own LLVMContext, so units are compiled on separate threads.
//
// For every analog module the back end emits (ABI: runtime/vams_model.h):
//   <name>_setup       parameter- and temperature-only values, computed once, cached
//   <name>_eval_nodes  one instance in the form a circuit simulator's matrix needs (the
//                      node form): a residual per node (current, charge) and a sparse
//                      Jacobian; the derivatives along the unknowns in vectors
//   <name>_eval_nodes_resist  the resistive slice of it (what a DC iteration needs)
//   <name>_eval_nodes_batch   many instances; every operation is a full-width vector, one
//                      instance per lane (math functions: gm_ir.cpp)
//   vams_model_<name>  the descriptor
// With --emit=osdi the same kernels are published through an OSDI 0.4 descriptor
// (src/backend/osdi.cpp, runtime/osdi_0_4.h).
// A module with digital behaviour: digital_exe.cpp, digital_codegen.cpp.
#pragma once
#include <array>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "vams/base/work_queue.h"
#include "vams/ir/amir.h"
#include "vams/sim/charge_site.h"

namespace vams {
namespace be {
class ObjectCache;
}

// Osdi: an OSDI 0.4 shared library (for ngspice). Rtlil: Yosys RTLIL text for a
// digital-only design (written by src/rtlil/, not through LLVM). Core: a device as LLVM IR text (src/backend/core.cpp).
enum class EmitKind : uint8_t { None, Executable, StaticLib, SharedLib, Osdi, Rtlil, Core };

// The persistent object cache (src/backend/object_cache.h). Off unless the driver switches
// it on: a Compilation made by a tool or a test writes nothing to disk.
struct CacheOptions {
  bool enabled = false;            // --no-cache
  std::string dir;                 // --cache-dir, $VERA_CACHE_DIR; empty: $XDG_CACHE_HOME/vera or ~/.cache/vera
  uint64_t maxBytes = 1ull << 30;  // --cache-size
  bool verify = false;             // --cache-verify: compile on a hit too, and compare
  bool stats = false;              // --cache-stats
};

// Link-time optimisation with the run-time library (link.cpp): Auto: the modules that call it
// at -O2 and above; All: every module; Off.
enum class LtoMode : uint8_t { Off, Auto, All };

// What a run of the compiler gives the back end besides the options: none of it changes what
// a model computes, and only `lto` changes the bytes of an output.
struct BackendServices {
  be::ObjectCache* cache = nullptr;
  ThreadPool* threads = nullptr;               // null: this thread only
  LtoMode lto = LtoMode::Off;                  // Off also when the tools for it are missing
  std::unordered_set<std::string> ltoSymbols;  // the run-time library's functions that are worth it (Auto)
  std::string lld;                             // LLVM's linker (findLld), or empty
};

// --gpu=nvptx64|amdgcn[:processor]: a target of the GPU kernels (src/backend/gpu_kernel.cpp).
// Host: the same device code for this machine, for tests.
struct GpuTarget {
  enum Kind : uint8_t { Nvptx64, Amdgcn, Host } kind = Nvptx64;
  std::string cpu;
  std::string name() const { return kind == Host ? "host" : (kind == Nvptx64 ? "nvptx64:" : "amdgcn:") + cpu; }
};

struct CodegenOptions {
  std::string
      symbolSuffix;  // of the models' symbols: one of several structures of a module in a program (TestbenchEmbed::structures)
  int optLevel = 2;            // -O0 .. -O3: LLVM's pipeline on top of the AMIR passes
  std::string cpu;             // --target-cpu: native, x86-64, x86-64-v2/-v3/-v4, or an LLVM CPU name, then features:
                               // `x86-64-v3,+avx512f`; empty: native
  unsigned vectorWidth = 0;    // --vector-width: doubles per vector; 0 = the widest the CPU has
  bool fastMath = false;       // --fast-math
  bool order = true;  // --no-order: a compact model's kernel keeps the order LLVM's passes left (src/backend/order.cpp)
  bool coreValues = false;      // --values: of a device of --emit=core the operating-point values alone
  bool coreMessages = false;    // --messages: ... what its source prints
  bool coreDigital = false;     // --digital: ... its digital half, or a Verilog design
  uint64_t coreSource = 0;      // of the files it is made of, as they stand: the same for a device and its values
  bool vectorMath = true;       // --no-vector-math: math functions once per lane in vector code (the same results)
  bool freezeParams = false;    // --freeze-params
  unsigned units = 0;           // --codegen-units: 0 = 16 (fixed, so the output does not depend on -j)
  std::vector<GpuTarget> gpu;   // --gpu: with --emit=shared|lib, images in the library; alone, the image is the output
  std::string linker = "cc";    // --linker: the driver used to link, where lld does not do it alone (link.cpp)
  std::string archiver = "ar";  // --ar
  LtoMode lto = LtoMode::Auto;  // --lto
  BackendServices* services = nullptr;  // the driver's; null: no cache, one thread, no LTO
  std::string runtimeDir;               // where libvamsrt.a and libvamsosdi.a are; empty = next to the compiler
  EmitKind emit = EmitKind::None;       // set by the driver: an OSDI library hides every symbol but OSDI's own
  bool pointKernel = false;             // --point-kernel: also generate eval_point (always generated for an executable)
  // --small-signal: also generate eval_small_signal (vams_contract.small_signal: an ac
  // analysis with every operator's frequency response); the driver sets it for an executable
  // or a --testbench-device library whose testbench has a small-signal analysis.
  bool smallSignal = false;
  // --domain-errors: a library's models carry the checks of LRM 4.2.4 and 4.3.2 (a function
  // outside its domain, `x % 0`), for a host that asks for them (VAMS_HOST_DOMAIN_ERRORS),
  // also where a model needs nothing else of the run-time library. --testbench-device implies it.
  bool domainErrors = false;
  bool verify = false;        // --verify-each: also the components of a digital design
  bool skipSysTasks = false;  // --skip-systasks: compile a module's numbers and leave its system tasks out (tests)
  int osdiPade =
      0;  // --osdi-absdelay=pade[:n]: absdelay in an OSDI library as a rational filter of that order; 0: the operator with its history
  int osdiVersion = 4;       // --osdi-version=0.3|0.4|0.5: the minor version an OSDI library is written in
  bool osdiCalcAll = false;  // --osdi-calc=all: an OSDI eval computes everything whatever CALC_* flags it is given
  bool testbenchDevice =
      false;  // --testbench-device: a library (--emit=shared|lib|osdi) of the source's top module as its `//!`
              // testbench sees it (structural `//! param` values, every analog module, contributions or not),
              // for a host that runs that testbench through the library (`./model --device=lib:...`)
};

struct TargetInfo {
  std::string triple, cpu, features, llvmVersion;
  unsigned vectorWidth = 2;  // doubles per vector for batch kernels
  bool avx2 = false, avx512 = false, fma = false, gpu = false;
  bool isCard() const {
    return triple.starts_with("nvptx") || triple.starts_with("amdgcn");
  }  // (`gpu`: also the lanes of a host)
};
std::expected<TargetInfo, std::string> resolveTarget(const CodegenOptions& options);
// Empty, or why there is no code for --target-cpu: a name that this LLVM does not know, a processor that cannot carry it. Before there
// are threads: it asks a process of its own.
std::string targetError(const CodegenOptions& options);
// The node form of a module: what a circuit simulator stamps. A contribution
// `I(p, n) <+ i + ddt(q)` adds +i to the resistive residual of node p and -i to that of
// node n, and +q / -q to their reactive residuals (charges; the simulator
// differentiates). The Jacobian is the list of (row node, column node) pairs that can be
// non-zero, each with a resistive value dI/dV and a reactive value dQ/dV. What has no such
// form (a potential contribution, a ddt() that does not enter linearly) gets an unknown of
// its own (src/backend/kernel/).
struct NodeEntry {
  uint32_t row = 0, col = 0;  // nodes: d(residual of row) / d(potential or flow of col)
  bool resist = false, react = false;
  BindingTime resistTime = BindingTime::Const,
              reactTime = BindingTime::Const;  // latest binding time of the summed terms
};

// One module to generate code for.
struct ModelInput {
  const AmirModule* analog = nullptr;
  bool digital = false;  // its descriptor has a digital part, which another object defines (addDigitalModels)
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
  std::vector<uint32_t> ddtNode;  // ... and the AST node of each call (AMIR: ir::Body::origin of its `ddt`)
  struct Meta {
    std::string kind, name, desc, units;
    bool hasDesc = false, hasUnits = false;
  };
  std::vector<Meta> meta;
  // --emit=osdi, per unknown: its nature and the nature of its balance (a net: potential and
  // flow; a branch flow: flow and potential). A nature without a name: none.
  struct Nature {
    std::string name, access, units;
    double abstol = 0.0;
    bool operator==(const Nature&) const = default;
  };
  std::vector<Nature> unknownNature, residualNature;
  Symbol name() const { return analog->name; }
};

// What the OSDI registry (compileRegistry) needs to know about one module to build its
// OsdiDescriptor: counts and blob offsets. The tables and callbacks themselves are
// symbols `<name>_osdi_*` defined by the module's codegen unit.
struct OsdiModel {
  std::string name;
  uint32_t numNodes = 0, numTerminals = 0, numEntries = 0, numResistEntries = 0, numReactEntries = 0;
  uint32_t numParams = 0;  // parameters of the module (the OSDI table has 2 * numParams + 1 records)
  uint32_t numStates = 0;  // doubles of state (OsdiSimInfo prev_state / next_state): one per $limit
  uint32_t numCollapsible = 0, numNoise = 0, numOpvars = 0;
  uint32_t limitKinds = 0;  // bit k: a $limit asks for limiting function k (vams_lim_kind)
  uint32_t nodeMappingOffset = 0, jacobianPtrResistOffset = 0, stateIdxOffset = 0, collapsedOffset = 0,
           instanceSize = 0, modelSize = 0;
  uint32_t boundStepOffset = 0xffffffffu;
  uint32_t moduleFlags = 0;                                       // MODULEFLAG_*
  std::vector<ModelInput::Nature> unknownNature, residualNature;  // per node (0.4 on)
};

// What the back end makes of one unit: LLVM modules, still to be compiled (each in an
// LLVMContext of its own, so on any thread), or the finished objects when the cache had them.
struct ObjectCode {
  std::vector<std::string>
      objects;  // relocatable object files (or LTO bitcode), one per module; empty until its task ran
  struct Deferred {
    uint64_t weight = 0;                                     // how long it will take, relative to others
    std::function<std::string(std::string& error)> compile;  // the bytes of objects[k]
  };
  std::vector<Deferred> deferred;  // one per object, or none: the objects are there
  std::string ir;                  // --dump=llvm / llvm-opt
  std::string error;
  std::string unimplemented;    // the input uses something the back end does not support yet (not a bug)
  std::vector<OsdiModel> osdi;  // EmitKind::Osdi: one per model of the unit
};
// Runs what `code` still has to compile on the threads of options.services and moves
// the objects to the end of `objects`. Returns the first error, or nothing.
std::string compileDeferred(ObjectCode& code, const CodegenOptions& options, std::vector<std::string>& objects);
namespace be {
// Consecutive members (models of a codegen unit, functions of an LLVM module) grouped into
// about `target`: does a group end after this one? It depends on this member's name and
// size alone, so that an edit moves no other boundary (llvm_partition.cpp).
bool boundaryAfter(std::string_view name, size_t weight, size_t target);
}  // namespace be
enum class IrDump : uint8_t { None, Emitted, Optimized };
// Compiles one codegen unit. Thread-safe: every call uses its own LLVMContext.
ObjectCode compileModels(std::span<const ModelInput> models, const StringInterner& strings,
                         const CodegenOptions& options, const TargetInfo& target, IrDump dump, bool wantObject);
// What an executable embeds to run the testbench of its source (vams_testbench,
// runtime/vams_model.h): the driver fills it from the compilation.
struct TestbenchEmbed {
  std::string text, input, title, unsupported, diagnostics;
  std::vector<double> abstol;  // per unknown of the top model: nets, then branch flows
  std::vector<std::array<std::string, 3>>
      unknownNames;                            // per unknown: its name, and its pos and neg as the runner names them
  std::vector<double> nodeset;                 // per unknown: its nodeset (LRM 3.6.3.3), NaN: none
  double timeUnit = 1.0, timePrecision = 1.0;  // runTimescale (vams/run/runner.h)
  std::vector<ChargeSite> charges;             // Device::chargeSites
  struct Card {
    std::vector<std::pair<std::string, double>> settings;
    std::vector<double> values;  // every parameter
  };
  std::vector<Card> cards;
  std::vector<std::pair<std::string, std::string>>
      aliases;  // `aliasparam`: (alias, the parameter or `$mfactor` it sets)
  // A split Verilog-AMS design: the links of the digital half (vams_mixed); its program is
  // the object that defines `vd_mixed_program` (src/backend/digital_exe.cpp).
  struct Mixed {
    bool present = false;
    uint32_t memoryCells = 0;  // the links themselves are in the digital half's image
    std::string model;         // the analog model whose memory cells they name
  } mixed;
  // What the model was compiled with (vams_testbench.given_names), and the same module with other
  // values of the parameters its structure depends on: its symbols end with `suffix`.
  std::vector<std::pair<std::string, double>> given, set;
  std::string suffix;
  std::vector<TestbenchEmbed> structures;
};
// The table of all models (vams_models, vams_model_count) and, for executables, vams_top
// and, with a testbench, vams_top_testbench.
// `libraryMixed`: a shared library of a split design also exports its digital half
// (vams_library_mixed, ABI 9).
ObjectCode compileRegistry(std::span<const std::string> modelNames, const std::string& top,
                           const CodegenOptions& options, const TargetInfo& target,
                           const TestbenchEmbed* testbench = nullptr,
                           const TestbenchEmbed::Mixed* libraryMixed = nullptr);
// The same for an OSDI library: OSDI_DESCRIPTORS and the other exported OSDI symbols.
ObjectCode compileOsdiRegistry(std::span<const OsdiModel> models, const CodegenOptions& options,
                               const TargetInfo& target);

// Writes the objects to a temporary directory and produces the output file: `ar` for a
// static library, the C compiler driver for a shared library or an executable (which
// also links libvamsrt.a, the small runtime that provides main).
// `--emit=exe` of a Verilog design (src/backend/digital_exe.cpp): the design compiled to
// a program that prints what `vera --run` prints. Returns the driver's exit status.
struct Options;
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
// `--emit=shared|lib` of a Verilog design: one event-driven digital model per top module
// (vams_digital, runtime/vams_model.h ABI 6).
int buildDigitalLibrary(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
// The digital half of a split Verilog-AMS design (src/mixed) in an executable: with analog
// modules, its program object and the links the testbench embeds; without, a program of
// its own (`prefix`: the compiler's diagnostics as `vera --run` prints them first).
struct Compilation;
// A shared library of a split design gets the same (`mixed`, exported as vams_library_mixed).
bool addMixedDigital(Compilation& c, const Options& options, const std::string& top, TestbenchEmbed::Mixed& mixed,
                     std::vector<std::string>& objects, std::string& err);
int buildMixedDigitalOnly(Compilation& c, const Options& options, const std::string& prefix, std::string& err);
// Of a mixed design: where its device has what the digital half knows, by the numbers that the simulator counts.
struct CoreAcross {
  std::vector<uint32_t> stateOf, fieldOf;  // per cell of the module's memory; kNone32: none
  std::vector<uint32_t> kept, carried;     // states (vams_core_digital)
  uint32_t noValue = kNone32;
};
// The digital file of --emit=core of a split design: of the one that `device` has `across` of, or (null) of one without analog
// modules, whose top has the pins. False: c.diags says why there is none.
bool coreDigitalHalf(Compilation& c, const ModelInput* device, const std::string& name, const CoreAcross& across,
                     std::string& ir);
// The digital models (vams_digital) of a library from a split design; `names`: its models so far.
bool addDigitalModels(Compilation& c, const Options& options, std::vector<std::string>& names,
                      std::vector<std::string>& objects, std::string& err);
bool mixedDigitalOnly(const Compilation& c);  // split, nothing analog
bool mixedWithDigital(
    const Compilation& c);  // split, with analog modules (the runner runs the digital half, empty or not)

std::expected<void, std::string> linkOutput(EmitKind kind, std::span<const std::string> objects,
                                            const std::string& output, const CodegenOptions& options,
                                            const TargetInfo& target);
// The linker and whether LTO is possible for this output (services.lld, services.lto).
std::string findLld();  // empty: none
// Links `objects` (their bytes) with that linker and nothing else: no C compiler, no start files, no library that
// `flags` does not name. `flags`: as GNU ld takes them, files by their absolute paths. The linked file, or an error.
std::expected<std::string, std::string> linkWithLld(std::span<const std::string> objects,
                                                    const std::vector<std::string>& flags);
// Writes `bytes` beside the output file and puts them in its place. So a program that has the old file open keeps it, of two that
// write the same file at once one wins and the file is whole at any time, and where the disk is full the old one stays.
std::expected<void, std::string> writeOutput(const std::string& output, std::string_view bytes, bool executable);
void resolveTools(const CodegenOptions& options, EmitKind emit, BackendServices& services);
// lib<stem>.a, lib<stem>.so or <stem>, next to the current directory.
std::string defaultOutputName(EmitKind kind, const std::string& firstInput);

uint32_t contributionCount(const AmirModule& m);  // the direct ones to a pair of nets (vams_model.contribs)
bool hasContributions(const AmirModule& m);       // of any kind

// What the kernels compiled from the control-flow graph (src/backend/kernel/)
// cannot compile in `m`: the first op that needs the run-time library (an analog
// operator, a function that depends on the simulator's context, a system task unless
// `skipSysTasks`), or empty.
std::string cfgKernelGap(const AmirModule& m, bool skipSysTasks);
// Do the kernels of `m` call the run-time library (vams_env, runtime/vams_model.h)?
bool cfgNeedsEnv(const AmirModule& m, bool skipSysTasks);
bool amirDomainChecks(const AmirModule& m);  // compiled with --domain-errors, and it has operations to check
// The math library's functions as object code for `target`, for tests and measurements
// (tools/vera-gm): `gmt_<name>_<lanes>(const double* a, const double* b, double* out, size_t n)`
// for each of `lanes` (n a multiple of it). `ir`: the module after LLVM's passes, if not null.
std::string compileMathTest(const TargetInfo& target, std::span<const unsigned> lanes, std::string* ir,
                            std::string& error);

// ---- GPU kernels (gpu_kernel.cpp) ----
// Empty, or why this VerA cannot make images for the target (LLVM built without it, a
// processor name that is none).
std::string gpuTargetError(const GpuTarget& gpu);
// What keeps the module off a GPU: every construct that needs the run-time library, with the
// AST node of its first use (0: none known). Empty: the kernels can be made.
struct GpuGap {
  std::string what;
  uint32_t origin = 0;
};
std::vector<GpuGap> gpuGaps(const AmirModule& m, const CodegenOptions& options, const StringInterner& strings);
std::string gpuGapText(std::span<const GpuGap> gaps);

struct CoreText {
  std::string ir;
  std::vector<GpuGap> unlimited;  // the calls of $limit that limit nothing, and why
  CoreAcross across = {};
};
// The module with its first point in instructions (coreOperators): an `@(initial_step)` that sets variables from the card for good runs at
// every evaluation, another one while no point was accepted. Null: it has none of them.
std::unique_ptr<AmirModule> coreModule(const AmirModule& m, const std::function<Symbol(std::string_view)>& intern);
// --emit=core: the module as LLVM IR text that needs no library, its symbols `vera_v15_<name>__*` (docs/core.md). The
// error: what it uses that this output has no place for.
std::expected<CoreText, std::string> compileCore(const ModelInput& in, const StringInterner& strings,
                                                 const CodegenOptions& options, const TargetInfo& host,
                                                 const std::string& name);
// A straight-line kernel of the device for a few cards that decide alike (src/backend/straight).
struct CoreShape {
  std::string model, kernel;  // the names in the symbols
  std::string reference;      // a terminal, or none
  bool units = false;         // fold values of 0, 1 and -1 too, not decisions alone
  struct Card {
    std::vector<double> params;  // finished
    std::vector<uint8_t> given;
    double temperature = 300.15;
    std::vector<std::pair<std::string, double>> simulator;  // what $simparam answers
    std::vector<std::pair<std::string, double>> settings;   // as the file has them
  };
  std::vector<Card> cards;
  std::vector<Card> near;  // the same with the given numbers a little aside: what is 1 on `cards` by chance is not here
};
// `origin` of an error: its place in the source, 0 for none.
std::expected<CoreText, GpuGap> compileCoreKernel(const ModelInput& in, const StringInterner& strings,
                                                  const CodegenOptions& options, const TargetInfo& host, const CoreShape& shape);
// What a module uses that this output has no place for.
std::vector<GpuGap> coreGaps(const ModelInput& in, const CodegenOptions& options, const StringInterner& strings);
// The object of such a text, by the LLVM VerA runs with: what the simulator does with its own (for tests).
std::string coreObject(const std::string& text, const TargetInfo& target, int optLevel, std::string& error);
// --shared: such objects of one device as a shared library that needs no other.
std::expected<std::string, std::string> coreLibrary(std::vector<std::string> objects, const TargetInfo& target);

// The image of the modules' kernels: PTX text, an AMD code object, or for Host a relocatable
// object. `ir`: also append the optimised LLVM IR.
std::string compileGpuImage(std::span<const ModelInput> models, const StringInterner& strings,
                            const CodegenOptions& options, const GpuTarget& gpu, const TargetInfo& host,
                            std::string* ir, std::string& error);
// Image number `index` of a module as an object of its library.
ObjectCode compileGpuBlob(const ModelInput& in, size_t index, const StringInterner& strings,
                          const CodegenOptions& options, const GpuTarget& gpu, const TargetInfo& host);

// --dump=kernel for one analog module: the body the kernels are made of, how a batch runs, the node form. Returns what
// the kernels cannot compile, or nothing.
std::string printKernelDump(const AmirModule& m, const CodegenOptions& options, const StringInterner& strings,
                            std::string& out);

}  // namespace vams
