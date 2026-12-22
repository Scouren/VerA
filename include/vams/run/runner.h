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

namespace vams {

// Runs the testbench of the compilation's root file. `c` must have been compiled through
// the Lower stage without errors. The transcript is appended to `out`, messages about
// the run itself to `err`. `options.title` is filled in from the input's name if empty.
int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err);
// The `timescale in force where module `module` is declared, into ro.timeUnit and
// ro.timePrecision (for `vamsc --run` and for the testbench of an executable).
void runTimescale(const Compilation& c, size_t module, RunOptions& ro);
// Loads the VPI applications of `--vpi` (once) and runs their startup routines; an analog
// run does it before semantic analysis (src/vpi/analog_systf.h). False: `err` says why.
bool loadVpiApplications(const Options& options, std::string& err);
// The module the testbench runs (an index into c.hir.modules, SIZE_MAX: none): a root of the
// elaborated hierarchy; the last one with analog behaviour that has every net the testbench
// biases, sweeps or waves, else the last one with analog behaviour, else the last one.
size_t testbenchModule(const Compilation& c, const Testbench* tb);

}  // namespace vams
