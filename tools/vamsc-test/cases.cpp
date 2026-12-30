// Files with many small programs (tests/lrm/), through --run or a compiled route.
#include <unistd.h>

#include <algorithm>
#include <map>

#include "harness.h"

// ---- many small programs in one file (tests/lrm/) ------------------------------------------------
// `//= NAME ok|fail|compile|reject CODE [arguments]` starts a program; what precedes the first one
// is put before each of them (not with `alone` as the first argument).
//   run      as ok, but not through the compiled routes (a twin of a program that is)
//   ok       --run ends with status 0, prints `ok=1` and never `ok=0` (the program checks itself)
//   fail     --run ends with an error the run finds
//   compile  no error
//   reject   the compiler reports CODE as an error
// `@lin(a,b,n)` stands for n + 1 evenly spaced numbers. `route` is "run", or what a program that
// runs is built as: "exe", or "lib", "static" (an archive) or "osdi" for its device with the executable as its simulator.
namespace {
std::string expandGrids(const std::string& s) {
  std::string out;
  for (size_t i = 0;;) {
    const size_t at = s.find("@lin(", i);
    out += s.substr(i, at == std::string::npos ? at : at - i);
    if (at == std::string::npos) return out;
    const char* p = s.c_str() + at + 5;
    double v[3] = {0, 0, 1};
    for (double& x : v) {
      char* end = nullptr;
      x = std::strtod(p, &end);
      const double scale = *end == 'm' ? 1e3 : *end == 'u' ? 1e6 : *end == 'n' ? 1e9 : *end == 'p' ? 1e12 : 1;
      if (scale != 1) ++end;
      x /= scale;
      p = end + 1;
    }
    const int n = static_cast<int>(v[2]);
    for (int k = 0; k <= n; ++k) out += std::format("{}{}", k ? ", " : "", v[0] + (v[1] - v[0]) * k / n);
    i = static_cast<size_t>(p - s.c_str());
  }
}

struct Case {
  std::vector<std::string> head;  // the words of its `//=` line
  std::string text;
  std::string name() const { return head[0]; }
  std::string kind() const { return head.size() > 1 ? head[1] : ""; }
  std::string code() const { return kind() == "reject" && head.size() > 2 ? head[2] : ""; }
  size_t firstOption() const { return kind() == "reject" ? 3 : 2; }
  bool alone() const { return head.size() > firstOption() && head[firstOption()] == "alone"; }
  bool runs() const { return kind() == "ok" || kind() == "fail" || kind() == "run"; }
};

// One program on its way through a route.
struct CaseRun {
  const std::vector<std::string>& args;  // of the whole file
  const Case& c;
  const std::string& route;
  const fs::path &dir, file;
  std::string out{};
  int code = 0;

  int compile(std::vector<std::string> options);
  bool buildLibrary(const std::string& library);
  bool throughRoute();
};

int CaseRun::compile(std::vector<std::string> options) {
  options.insert(options.begin(), {"-I", "stdlib", "-I", "tests/lrm/inputs", "--verify-each", "--color=never"});
  options.insert(options.end(), args.begin(), args.end());
  const size_t own = std::min(c.firstOption() + c.alone(), c.head.size());
  options.insert(options.end(), c.head.begin() + static_cast<std::ptrdiff_t>(own), c.head.end());
  options.push_back(file.string());
  const auto parsed = parseArgs(options);
  if (!parsed) {
    out = parsed.error();
    return code = 2;
  }
  std::string err;
  code = runCompiler(*parsed, out, err);
  out += err;
  return code;
}

bool CaseRun::buildLibrary(const std::string& library) {
  if (route != "static")
    return compile({"--testbench-device", route == "osdi" ? "--emit=osdi" : "--emit=shared", "-O1", "-o", library}) ==
           0;
  // An archive, linked into a library as a host would link it.
  if (compile({"--testbench-device", "--emit=lib", "-O1", "-o", library + ".a"})) return false;
  code =
      runInShell(std::format("c++ -shared -o {0} -Wl,--whole-archive {0}.a -Wl,--no-whole-archive "
                             "{1}/libvamsdev.a {1}/libvamsdig.a {1}/libvamssim.a -lm > {2}/out.txt 2>&1",
                             library, fs::path(VAMS_VAMSC).parent_path().string(), dir.string()));
  if (code) out += readFile(dir / "out.txt");
  return code == 0;
}

// Built, and run; false: the route has nothing like it.
bool CaseRun::throughRoute() {
  std::string command = (dir / "m").string();
  if (compile({"--emit=exe", "-O1", "-o", command}) == 0 && route != "exe") {
    const std::string library = (dir / ("m." + route)).string();
    buildLibrary(library);
    command += " --device=" + (route == "static" ? "lib" : route) + ":" + library;
  }
  if (code)  // OSDI has no digital half
    return !(route == "osdi" && out.find("error[VA0902]") != std::string::npos &&
             (out.find("digital") != std::string::npos || out.find("without analog modules") != std::string::npos));
  code = exitStatus(runInShell(std::format("{} > {}/out.txt 2>&1 < /dev/null", command, dir.string())));
  out = readFile(dir / "out.txt");
  // Its testbench is a mixed-signal or a digital one.
  return code != 70 || (out.find("no OSDI route") == std::string::npos &&
                        out.find("a Verilog design through a library device") == std::string::npos);
}

bool isAsExpected(const Case& c, int code, const std::string& out) {
  const std::string kind = c.kind();
  const bool found = out.find("ok=1") != std::string::npos, failed = out.find("ok=0") != std::string::npos;
  if (kind == "ok" || kind == "run") return code == 0 && found && !failed;
  if (kind == "fail") return code > 0 && code < 126 && !failed;
  if (kind == "compile") return code == 0;
  return kind == "reject" && code == 1 && !c.code().empty() && out.find("error[" + c.code() + "]") != std::string::npos;
}

// The first lines of what it said, the failed checks if there are any.
std::string excerpt(const std::string& out) {
  std::string text;
  int shown = 0;
  const bool checks = out.find("ok=0") != std::string::npos;
  for (const std::string& l : splitLines(out))
    if (!trim(l).empty() && (!checks || l.find("ok=0") != std::string::npos) && shown++ < 6)
      text += "        " + l + "\n";
  return text;
}

// The programs of the file that tests/lrm/routes.known lists for the route -> seen to differ.
std::map<std::string, bool> knownToDiffer(const fs::path& path, const std::string& route) {
  std::map<std::string, bool> known;
  if (route == "run") return known;
  const std::string via = route + ":" + path.stem().string() + "/";
  for (const std::string& line : splitLines(readFile(path.parent_path() / "routes.known")))
    if (const std::string first = line.substr(0, line.find(' ')); first.starts_with(via))
      known[first.substr(via.size())] = false;
  return known;
}
}  // namespace

Outcome runCases(const fs::path& path, const TestSpec& t, const std::string& route, const std::string& only) {
  std::string prelude, report;
  std::vector<Case> cases;
  for (const std::string& line : splitLines(readFile(path))) {
    if (line.starts_with("//= "))
      cases.push_back({splitWords(std::string_view(line).substr(4)), ""});
    else if (!line.starts_with("//@"))
      (cases.empty() ? prelude : cases.back().text) += line + "\n";
  }
  if (cases.empty()) return fail("    no `//=` program\n");
  std::erase_if(cases, [&](const Case& c) {
    if (!only.empty() && c.name().find(only) == std::string::npos) return true;
    if (route != "run" && (!c.runs() || c.kind() == "run")) return true;
    // OSDI has no small-signal sources: every solution is 0.
    return route == "osdi" && c.text.find("//! acsol") != std::string::npos;
  });
  std::map<std::string, bool> known = knownToDiffer(path, route);
  const fs::path dir = fs::temp_directory_path() / std::format("vamsc-cases-{}", getpid());
  auto place = [&](size_t i) {
    return dir / std::to_string(i);
  };
  inProcesses(cases.size(), [&](size_t i) {
    const Case& c = cases[i];
    fs::create_directories(place(i));
    CaseRun run{t.args, c, route, place(i), place(i) / (c.name() + path.extension().string())};
    writeFile(run.file, (c.alone() ? "" : prelude) + expandGrids(c.text));
    bool judged = true;
    if (!c.runs() || route == "run")
      run.compile(c.runs() ? std::vector<std::string>{"--run"} : std::vector<std::string>{});
    else
      judged = run.throughRoute();
    std::string verdict = !judged ? "nothing like it" : isAsExpected(c, run.code, run.out) ? "good" : "";
    if (verdict.empty())
      verdict = std::format("    {}: expected {}{}, status {}\n", c.name(), c.kind(),
                            c.code().empty() ? "" : " " + c.code(), run.code) +
                excerpt(run.out);
    writeFile(place(i) / "verdict", verdict);
  });
  for (size_t i = 0; i < cases.size(); ++i) {
    const std::string name = cases[i].name();
    std::string verdict = readFile(place(i) / "verdict");
    if (verdict.empty()) verdict = "    " + name + ": the compiler ended the test\n";
    if (verdict == "nothing like it") continue;
    const bool good = verdict == "good";
    if (auto k = known.find(name); k != known.end()) {
      k->second = true;
      if (good) report += "    " + name + ": listed in tests/lrm/routes.known, but works: remove the line\n";
    } else if (!good) {
      report += verdict;
    }
  }
  fs::remove_all(dir);
  if (only.empty())
    for (const auto& [name, seen] : known)
      if (!seen) report += "    " + name + ": listed in tests/lrm/routes.known, but there is no such program\n";
  return report.empty() ? Outcome{} : fail(report);
}
