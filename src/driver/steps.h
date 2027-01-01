// The steps of a compilation that have the back end behind them (compilation.cpp calls them).
#pragma once
#include <memory>
#include <span>

#include "vams/driver/compilation.h"

namespace vams {

// emit.cpp: AMIR to the objects of the codegen units, or a dump of the kernels or the LLVM IR.
void emitMachineCode(Compilation& c, ThreadPool* threads, WorkQueue* queue);

// output.cpp: the objects of every input, linked with what they need into the output. `diagnostics`: what the
// compiler said about the source, for a testbench program to say again. Returns the exit code.
int linkUnits(std::span<const std::unique_ptr<Compilation>> units, const Options& options,
              const std::string& diagnostics, bool stderrIsTerminal, ThreadPool* pool, std::string& err);

// Whether the source has `//!` lines: a testbench, which --run runs and a program contains.
bool hasTestbench(const Compilation& c);

// The shape in file `path`, its cards finished by module number `module` (shape.cpp).
std::expected<CoreShape, std::string> shapeOf(const Compilation& c, size_t module, const std::string& path);

}  // namespace vams
