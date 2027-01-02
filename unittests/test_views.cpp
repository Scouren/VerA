// What a dump looks at is compiled once: for equal instances (src/backend/digital_flow_twins.cpp), and for the nets that
// other nets hang on (Flow::cutViews). Counted in the emitted code.
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>

#include "helpers.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {
struct Views {
  size_t instructions = 0, large = 0;  // large: functions of more than 100
};
Views viewsOf(std::string source, unsigned instances) {
  const std::string was = "N = 12";
  source.replace(source.find(was), was.size(), "N = " + std::to_string(instances));
  const fs::path dir = fs::temp_directory_path() / std::format("vera-ut-views-{}", getpid()), file = dir / "d.v";
  fs::create_directories(dir);
  std::ofstream(file) << source;
  std::string out, err;
  const std::vector<std::string> args{"--emit=exe", "--dump=llvm", "-w", "-o", (dir / "d").string(), file.string()};
  CHECK_EQ(runCompiler(parseArgs(args).value(), out, err), 0);
  fs::remove_all(dir);
  Views v;
  std::istringstream lines(out.empty() ? err : out);
  bool inside = false;
  size_t n = 0;
  for (std::string line; std::getline(lines, line);) {
    if (line.starts_with("define")) inside = line.find("_view_") != std::string::npos, n = 0;
    if (inside && line.starts_with("  ")) ++n, ++v.instructions;
    if (inside && line == "}") v.large += n > 100, inside = false;
  }
  return v;
}
}  // namespace

TEST(what_a_dump_looks_at_is_compiled_once) {
  std::ostringstream source;
  source << std::ifstream("tests/run/digital_dump_equal_views.v").rdbuf();
  const Views few = viewsOf(source.str(), 12), many = viewsOf(source.str(), 36);
  if (!few.large || many.large != few.large)
    ut::fail(__FILE__, __LINE__, std::format("{} large functions for 12 instances, {} for 36", few.large, many.large));
  // A net that is one of theirs, chosen at run time, reads them: it does not compute them all again.
  if (many.instructions > few.instructions + 24 * 40)
    ut::fail(__FILE__, __LINE__,
             std::format("{} instructions for 12 instances, {} for 36", few.instructions, many.instructions));
}
