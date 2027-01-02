// Compiled digital Verilog, inside the back end (not a public header): the machine code
// of a design image (digital_codegen.cpp) and its link step (link.cpp).
#pragma once
#include <map>
#include <array>
#include <expected>
#include <span>
#include <set>
#include <string>

#include "vams/backend/codegen.h"
#include "vams/backend/llvm_c.h"
#include "vams/dig/kernel.h"

namespace vams {
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
int buildDigitalLibrary(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
int buildDigitalCore(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
// `program`: its hash, and, if no application is called in it, the ordinary program of the design beside it (kOrdinaryProgram).
struct VpiProgram;
int compileForVpi(const Options& options, VpiProgram& program, std::vector<std::string>& objects, std::string& out,
                  std::string& err, bool stderrIsTerminal);
// A program that takes VPI applications, of a design in any of the languages (vpi_exe.cpp).
int buildVpiProgram(const Options& options, ThreadPool* pool, std::string& out, std::string& err,
                    bool stderrIsTerminal);
}  // namespace vams

namespace vams::be {
// compileDigitalProgram: this name of a program is that of a whole design, with its kernels, without a `main`.
inline constexpr const char* kOrdinaryProgram = "vd_ordinary_program";
// One object file: a state machine per body of the bound design `kernel`, a function per
// compiled continuous assignment and event expression, its image `bytes` (vams/dig/image.h),
// `vd_program` and `main`.
// A model of the device contract library (vams_digital, ABI 6): its top module's ports.
struct DigitalModelSpec {
  std::string name;
  double tick = 1e-9;
  std::vector<std::string> portNames;
  std::vector<uint32_t> portWidth, portDecl;
  std::vector<uint8_t> portDir;
  const StringInterner* strings = nullptr;
  bool part =
      false;  // the module has an analog part, whose descriptor refers to vams_digital_<name>: no descriptor here
};
// The digital file of --emit=core (vams_core_digital in runtime/vams_core.h): the record and the three entries of `symbol`.
struct DigitalTurnSpec {
  std::string symbol;  // vera_v16_<name>__
  double tick = 1e-9;
  struct Value {
    std::string name;
    uint8_t kind = 0;
    uint32_t place = 0;          // of a mixed design: the device's state, or its field
    uint32_t decl = 0, bit = 0;  // of pins
  };
  std::vector<Value> in, out;
  bool device = false;  // of a mixed design
  std::vector<uint32_t> kept, carried;
  uint32_t noValue = 0xffffffffu;
};
// `turn`: the digital file of --emit=core; `model`: a library model (vams_model_<name>); else `programName` null: a program with
// `main`; else the vd_program is that exported global (a mixed design's digital half).
ObjectCode compileDigitalProgram(const dig::Kernel& kernel, const std::string& bytes, const CodegenOptions& options,
                                 const TargetInfo& target, IrDump dump, const char* programName,
                                 const DigitalModelSpec* model = nullptr, const DigitalTurnSpec* turn = nullptr);
// digital_cycle.cpp: the components of the design (vd_component) with their kernels, as constant
// tables of the module. No components: the program runs event by event; `note` says why.
struct Unit;
// Where generated code finds a cell that a component holds or computes (dig::vd_field), in the
// tiles that vd_loop::state points to.
struct CyclePlace {
  uint32_t comp = 0, view = ~0u;  // view: the function that computes it (~0u: it is a variable, always there)
  uint32_t bytes = 0, shift = 0;  // the element's size (0: a bit of a byte), and the first bit
  uint32_t width = 0, tile = 0;
  uint64_t offset = 0, plane = 0;  // plane: of its x and z bits (0: it has none)
};
struct CycleComponent {
  LLVMValueRef run = nullptr,
               check = nullptr;  // check: null when it cannot stop; else the cycle can be done when it gives 1
  std::vector<LLVMValueRef> views;
  std::vector<std::set<uint32_t>> needs;  // of a `flow`, per view: those that have to be run before it
  // A `flow` (null else): `step(tile, uniforms, fired)` is `run` for one cycle; `wake(tile, uniforms)`
  // (or null) comes before it when an input may have changed; `edges` as in vd_component.
  // `tick`: `step` without the groups that its own clocks wake.
  LLVMValueRef step = nullptr, tick = nullptr, wake = nullptr, edges = nullptr;
  bool clockNets = false;          // some of its own clocks are nets
  std::set<uint32_t> clockInputs;  // the variables that its own clocks hang on
  uint32_t groups = 0, tiles = 0, tileBytes = 0;
  uint64_t at = 0;       // its first tile
  uint32_t ordered = 0;  // vd_component's
};
struct CycleTables {
  LLVMValueRef components = nullptr, uniforms = nullptr, captured = nullptr, leads = nullptr, members = nullptr,
               evaluated = nullptr, says = nullptr;
  uint32_t numComponents = 0, numUniforms = 0, numCaptured = 0, numLeads = 0, numMembers = 0, numEvaluated = 0,
           numSays = 0;
  std::vector<uint8_t> derived;  // per object: 1 the components or the sweep compute it; + 2 the sweep reads it
  std::string note;
  std::vector<std::pair<uint32_t, uint32_t>> leadList;  // (object, element) of `leads`, once each
  // For the loops of a bench that run with the kernels inlined (digital_code_loops.cpp, Gen::Express).
  bool closed = false;  // every clocked process is in a component, and nobody waits for what they compute
  bool nearly = false;  // ... but for these (index in Plan::members, group): digital_fuse.h
  std::vector<std::pair<uint32_t, uint32_t>> others;
  std::vector<CycleComponent> comps;
  std::map<std::pair<uint32_t, uint32_t>, CyclePlace> places;  // (object, element)
  std::vector<std::array<uint32_t, 5>> uniformList;            // cell, object, width, net, word (dig::vd_uniform)
  std::vector<uint8_t> perLane;               // per object: a kernel reads it lane by lane from outside
  std::vector<uint8_t> idleCode, idleAssign;  // per code and assignment: only a kernel runs it, but for some first
                                              // moments (digital_cycle.cpp, idle)
};
CycleTables emitCycles(Unit& x, const dig::Kernel& k);
// Links it with libvamsdig.a and libvamssim.a; `vpi`: with libvamsvpi.a too, and the vpi_* routines visible to
// applications.
std::expected<void, std::string> linkDigitalProgram(std::span<const std::string> objects, const std::string& output,
                                                    const CodegenOptions& options, const TargetInfo& target,
                                                    bool vpi = false);
}  // namespace vams::be
