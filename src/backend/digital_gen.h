// Compiled digital Verilog, inside the back end (not a public header): the machine code
// of a design image (digital_codegen.cpp) and its link step (link.cpp).
#pragma once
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
};
// `model`: a library model (vams_model_<name>); else `programName` null: a program with
// `main`; else the vd_program is that exported global (a mixed design's digital half).
ObjectCode compileDigitalProgram(const dig::Kernel& kernel, const std::string& bytes, const CodegenOptions& options, const TargetInfo& target, IrDump dump,
                                 const char* programName, const DigitalModelSpec* model = nullptr);
// digital_cycle.cpp: the components of the design (vd_component) with their kernels, as constant
// tables of the module. No components: the program runs event by event; `note` says why.
struct Unit;
struct CycleTables {
  LLVMValueRef components = nullptr, uniforms = nullptr, captured = nullptr, leads = nullptr, members = nullptr;
  uint32_t numComponents = 0, numUniforms = 0, numCaptured = 0, numLeads = 0, numMembers = 0;
  std::vector<uint8_t> derived;   // per object: 1 the components or the sweep compute it; + 2 the sweep reads it
  std::string note;
};
CycleTables emitCycles(Unit& x, const dig::Kernel& k);
// Links it with libvamsdig.a and libvamssim.a.
std::expected<void, std::string> linkDigitalProgram(std::span<const std::string> objects, const std::string& output, const CodegenOptions& options,
                                                    const TargetInfo& target);
}  // namespace vams::be
