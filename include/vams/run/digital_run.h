// `vamsc --run design.v`: the driver side of the digital reference simulator.
// Compiles the Verilog inputs up to the syntax tree, elaborates and simulates them
// (include/vams/run/digital.h), renders the diagnostics and returns the exit status.
#pragma once
#include <string>

#include "vams/driver/options.h"

namespace vams {

// The transcript goes to `out`, rendered diagnostics to `err`.
//   0  the run ended normally        1  compile-time errors (nothing ran)
//   2  usage error                   3  the run ended with a run-time error
int runDigital(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal = false);

// The compile half alone, for tools that inspect the diagnostics (vamsc-test's ui mode):
// `c` has been run up to Stage::Parse without errors; this elaborates the design and
// leaves what it reports in c.diags. Nothing is simulated. Returns false on errors.
struct Compilation;
bool elaborateDigital(Compilation& c);

}  // namespace vams
