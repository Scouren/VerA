// Compiled digital Verilog, inside the back end (not a public header): the machine code
// of a design image (digital_codegen.cpp) and its link step (link.cpp).
#pragma once
#include <map>
#include <array>
#include <expected>
#include <span>
#include <string>

#include "vams/backend/codegen.h"
#include "vams/backend/llvm_c.h"
#include "vams/dig/kernel.h"

namespace vams {
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
int buildDigitalLibrary(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
}

namespace vams::be {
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
  bool part = false;   // the module has an analog part, whose descriptor refers to vams_digital_<name>: no descriptor here
};
// `model`: a library model (vams_model_<name>); else `programName` null: a program with
// `main`; else the vd_program is that exported global (a mixed design's digital half).
ObjectCode compileDigitalProgram(const dig::Kernel& kernel, const std::string& bytes, const CodegenOptions& options, const TargetInfo& target, IrDump dump,
                                 const char* programName, const DigitalModelSpec* model = nullptr);
// digital_cycle.cpp: the components of the design (vd_component) with their kernels, as constant
// tables of the module. No components: the program runs event by event; `note` says why.
struct Unit;
// Where generated code finds a cell that a component holds or computes (dig::vd_field), in the
// tiles that vd_loop::state points to.
struct CyclePlace {
  uint32_t comp = 0, view = ~0u;    // view: the function that computes it (~0u: it is a variable, always there)
  uint32_t bytes = 0, shift = 0;    // the element's size (0: a bit of a byte), and the first bit
  uint32_t width = 0, tile = 0;
  uint64_t offset = 0, plane = 0;   // plane: of its x and z bits (0: it has none)
};
struct CycleComponent {
  LLVMValueRef run = nullptr, check = nullptr;   // check: null when it cannot stop
  std::vector<LLVMValueRef> views;
  uint32_t groups = 0, tiles = 0, tileBytes = 0;
  uint64_t at = 0;                  // its first tile
};
struct CycleTables {
  LLVMValueRef components = nullptr, uniforms = nullptr, captured = nullptr, leads = nullptr, members = nullptr;
  uint32_t numComponents = 0, numUniforms = 0, numCaptured = 0, numLeads = 0, numMembers = 0;
  std::vector<uint8_t> derived;   // per object: 1 the components or the sweep compute it; + 2 the sweep reads it
  std::string note;
  // For the loops of a bench that run with the kernels inlined (digital_codegen.cpp, Express).
  bool closed = false;              // every clocked process is in a component, and nobody waits for what they compute
  std::vector<CycleComponent> comps;
  std::map<std::pair<uint32_t, uint32_t>, CyclePlace> places;   // (object, element)
  std::vector<std::array<uint32_t, 5>> uniformList;             // cell, object, width, net, word (dig::vd_uniform)
  std::vector<uint8_t> perLane;     // per object: a kernel reads it lane by lane from outside
};
CycleTables emitCycles(Unit& x, const dig::Kernel& k);
// Links it with libvamsdig.a and libvamssim.a.
std::expected<void, std::string> linkDigitalProgram(std::span<const std::string> objects, const std::string& output, const CodegenOptions& options,
                                                    const TargetInfo& target);
}  // namespace vams::be
