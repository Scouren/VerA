// vamsc: the command-line driver. All behaviour lives in the library (runCompiler), so
// that tests, the fuzzer and the benchmark exercise exactly what this binary runs.
#include <unistd.h>

#include <cstdio>
#include <string>
#include <vector>

#include "vams/driver/compilation.h"

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  auto options = vams::parseArgs(args, argc > 0 ? argv[0] : "vamsc");
  if (!options) {
    std::fprintf(stderr, "vamsc: %s\n", options.error().c_str());
    return 2;
  }
#ifdef VAMS_STDLIB_DIR
  options->includeDirs.push_back(VAMS_STDLIB_DIR);   // searched last: disciplines.vams, constants.vams
#endif
  std::string out, err;
  bool terminal = isatty(STDERR_FILENO) != 0 && std::getenv("NO_COLOR") == nullptr;
  int code = vams::runCompiler(*options, out, err, terminal);
  std::fputs(out.c_str(), stdout);
  std::fputs(err.c_str(), stderr);
  return code;
}
