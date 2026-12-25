// `vamsc --run model.va`: executes the testbench the source carries in its `//!` lines
// (sim/testbench.h) with the reference runner (sim/runner.h) on the AMIR interpreter
// (run/amir_device.h), and prints the transcript.
//
// The runner, the testbench and the transcript are in the `vamssim` library and know a
// model only as a device (sim/device.h); this file is the part that knows the compiler.
#pragma once
#include <string>

#include "vams/driver/compilation.h"
#include "vams/sim/runner.h"
#include "vams/sim/structures.h"

namespace vams {

// Runs the testbench of the compilation's root file. `c` must have been compiled through
// the Lower stage without errors. The transcript is appended to `out`, messages about
// the run itself to `err`. `options.title` is filled in from the input's name if empty.
int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err);
// The `timescale in force where module `module` is declared, into ro.timeUnit and
// ro.timePrecision (for `vamsc --run` and for the testbench of an executable).
void runTimescale(const Compilation& c, size_t module, RunOptions& ro);
// The whole of `vamsc --run`: every input compiled up to the IR, the testbench of the first one run; or, of
// Verilog sources, the digital simulator (digital_run.h). No back end. The exit status.
int runInputs(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal);
// The module the testbench runs (an index into c.hir.modules, SIZE_MAX: none): a root of the
// elaborated hierarchy; the last one with analog behaviour that has every net the testbench
// biases, sweeps or waves, else the last one with analog behaviour, else the last one.
size_t testbenchModule(const Compilation& c, const Testbench* tb);
// The parameters the structure of a module depends on (HParam::shape), and the design compiled
// again with values for some of them; `why`: what went wrong.
std::vector<std::string> structuralParams(const Compilation& c, size_t module);
// A `//! psweep` of one in a mixed-signal design, whose halves are made once: what the run refuses, or "".
std::string mixedSweepRefused(const Compilation& c, size_t module, const Testbench& tb);
std::unique_ptr<Compilation> compileStructure(const Compilation& c, const ShapeValues& values, std::string& why);

}  // namespace vams
