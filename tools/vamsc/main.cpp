// vamsc: the command-line driver. All behaviour lives in the library (runCompiler), so
// that tests, the fuzzer and the benchmark exercise exactly what this binary runs.
#include <cstdio>
#include <new>
#include <string>
#include <vector>

#include "vams/driver/compilation.h"
#include "vams/sim/transcript.h"

int main(int argc, char** argv) {
  std::set_new_handler(vams::outOfMemory);
  std::vector<std::string> args(argv + 1, argv + argc);
  auto options = vams::parseArgs(args, argc > 0 ? argv[0] : "vamsc");
  if (!options) {
    std::fprintf(stderr, "vamsc: %s\n", options.error().c_str());
    return 2;
  }
#ifdef VAMS_STDLIB_DIR
  options->includeDirs.push_back(VAMS_STDLIB_DIR);  // searched last: disciplines.vams, constants.vams
  options->args.push_back("-I" VAMS_STDLIB_DIR);
#endif
  return vams::runCommand([&](std::string& out, std::string& err, bool terminal) {
    return vams::runCompiler(*options, out, err, terminal);
  });
}
