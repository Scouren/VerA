// `vamsc --run design.v`: the driver side of the digital reference simulator.
// Compiles the Verilog inputs up to the syntax tree, elaborates and simulates them
// (include/vams/run/digital.h), renders the diagnostics and returns the exit status.
#pragma once
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/driver/options.h"
#include "vams/run/digital.h"

namespace vams {

// The transcript goes to `out`, rendered diagnostics to `err`.
//   0  the run ended normally        1  compile-time errors (nothing ran)
//   2  usage error                   3  the run ended with a run-time error
// `program`: the compiled code of the design, for a program that takes VPI applications (program_vpi.h).
int runDigital(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal = false,
               const dig::vd_program* program = nullptr, uint64_t programHash = 0);
// Loads the VPI applications of `--vpi`, once, and runs their startup routines (or declares the tasks --vpi-systf
// names); an analog run does it before semantic analysis (src/vpi/analog_systf.h). False: `err` says why.
bool loadVpiApplications(const Options& options, std::string& err);

// The compile half alone, for tools that inspect the diagnostics (vamsc-test's ui mode):
// `c` has been run up to Stage::Parse without errors; this elaborates the design and
// leaves what it reports in c.diags. Nothing is simulated. Returns false on errors.
struct Compilation;
bool elaborateDigital(Compilation& c);

// What `vamsc --run` and `vamsc --emit=exe` of Verilog share: the options the parse runs
// with (several files are one compilation unit, read in command-line order; the files of -y
// and -v libraries after them), and the simulator's options from the command line's and those.
Options digitalParseOptions(const Options& options);
DigitalRunOptions digitalRunOptions(const Options& options, const Options& parsed);

namespace dig {  // src/run/digital_libmap.cpp
std::unordered_map<std::string, std::vector<std::string>> libraryIncludeDirs(const std::string& libmap,
                                                                             const std::vector<std::string>& inputs);
std::vector<std::string> findLibraryFiles(const Options& options,
                                          const std::function<Options(const std::vector<std::string>&)>& parseOptions);
}  // namespace dig

}  // namespace vams
