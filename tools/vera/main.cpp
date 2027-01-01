// vera: the command-line driver. All behaviour lives in the library (runCompiler), so
// that tests, the fuzzer and the benchmark exercise exactly what this binary runs.
#include <cstdio>
#include <filesystem>
#include <new>
#include <string>
#include <vector>

#include "vams/driver/compilation.h"
#include "vams/sim/transcript.h"

// disciplines.vams, constants.vams, the SPICE primitives: in a folder `stdlib` beside the program, for one that was copied
// somewhere; in ../share/vera of an installation, wherever that lies; else where it was built.
static std::string stdlibDir() {
  std::error_code ec;
  const std::filesystem::path own = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
  for (const std::filesystem::path& at : {own / "stdlib", own.parent_path() / "share" / "vera" / "stdlib"})
    if (!own.empty() && std::filesystem::is_directory(at, ec)) return at.string();
  return VAMS_STDLIB_DIR;
}

int main(int argc, char** argv) {
  std::set_new_handler(vams::outOfMemory);
  std::vector<std::string> args(argv + 1, argv + argc);
  auto options = vams::parseArgs(args, argc > 0 ? argv[0] : "vera");
  if (!options) {
    std::fprintf(stderr, "vera: %s\n", options.error().c_str());
    return 2;
  }
  options->includeDirs.push_back(stdlibDir());  // searched last
  options->args.push_back("-I" + options->includeDirs.back());
#if __has_include("vams_commit.inc")  // (not of build.sh)
  options->build = VAMS_VERSION ", commit "
#include "vams_commit.inc"
      ;
#endif
  return vams::runCommand([&](std::string& out, std::string& err, bool terminal) {
    return vams::runCompiler(*options, out, err, terminal);
  });
}
