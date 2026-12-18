// Compiled digital Verilog, inside the back end (not a public header): the machine code
// of a design image (digital_codegen.cpp) and its link step (link.cpp).
#pragma once
#include <expected>
#include <span>
#include <string>

#include "vams/backend/codegen.h"
#include "vams_dig.h"

namespace vams {
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);
}

namespace vams::be {
// One object file: a state machine per body, a function per compiled continuous
// assignment and event expression, the image, `vd_program` and `main`.
ObjectCode compileDigitalProgram(const vd::Image& image, const CodegenOptions& options, const TargetInfo& target, IrDump dump);
// Links it with libvamsdig.a and libvamssim.a.
std::expected<void, std::string> linkDigitalProgram(std::span<const std::string> objects, const std::string& output, const CodegenOptions& options,
                                                    const TargetInfo& target);
}  // namespace vams::be
