// vera-test: the one runner for every data-driven suite under tests/.
//
// A test is a source file whose `//@` header lines say how to run it and what to check:
//
//   //@ check: golden      stdout (+ diagnostics) must equal <stem>.<dump>.golden
//   //@ check: ui          `//~ ERROR VA0302` annotations must match the diagnostics
//                          exactly (none missing, none extra) and the rendered text must
//                          equal <stem>.stderr
//   //@ check: filecheck   `// CHECK:` / `// CHECK-NEXT:` / `// CHECK-NOT:` lines against stdout
//   //@ check: numeric     Jacobian from the autodiff pass vs finite differences
//   //@ check: backend     an executable built by the LLVM back end, run, vs the AMIR interpreter
//   //@ check: osdi        an OSDI library built by the LLVM back end, loaded and driven by the
//                          OSDI host (tests/host/osdi_host.c), vs the AMIR interpreter (`//@ eval:`)
//                          and/or vs <stem>.osdi.golden (`//@ run:` = the host's arguments)
//   //@ stage: sema        -> --stop-after=sema
//   //@ dump: ast          -> --dump=ast
//   //@ args: -D FOO=1     extra compiler arguments
//   //@ check: run         build an executable, run it with `//@ run:`, compare its output (golden)
//   //@ run: en=1 : clk=1  arguments of the compiled program (digital: steps separated by `:`)
//   //@ eval: a=1.5 b=0    operating point for numeric / backend checks
//   //@ stdin: file        the standard input, a path from the project root (golden runs, --exe-vs-run)
//   //@ exit: 1            expected exit status (default: 1 iff an ERROR is annotated)
//   //@ revisions: a b     run once per revision; `//@[a] args: ...` and `//[a]~ ERROR ...`
//                          apply to revision `a` only
//
// Files ending in .inc are incremental-compilation scripts (see tests/incremental/).
//
//   vera-test [--root <project dir>] [--bless] [--filter <substring>] [--list]
//   vera-test --kernel-vs-machine [compiler options] file
//                          eval_point and eval_nodes of every analog module of the file against
//                          the reference interpreter, in process (kernels.cpp)
//   vera-test --exe-vs-run [--root <project dir>] [--filter <substring>]
//                          every source of tests/{run,backend,mixed,vpi} that runs (Verilog, or
//                          a `//!` testbench) through `vera --run` and through `vera --emit=exe`
//                          and its program: standard output, standard error and exit status must
//                          be the same (routes.cpp)
//
// --bless rewrites the expectation files (.golden, .stderr) from the current output:
// review the resulting `git diff` like any other change.
#include <unistd.h>

#include <algorithm>
#include <iostream>
#include <map>
#include <set>

#include "harness.h"

namespace {
std::vector<fs::path> findTests() {
  std::vector<fs::path> tests;
  for (const auto& entry : fs::recursive_directory_iterator("tests")) {
    const fs::path& p = entry.path();
    const std::string s = p.generic_string();
    // inputs/ holds include files, fuzz/ and bench/ have their own drivers.
    if (s.contains("/inputs/") || s.starts_with("tests/fuzz/") || s.starts_with("tests/bench/")) continue;
    if (entry.is_regular_file() && (isTestSource(p) || p.extension() == ".inc")) tests.push_back(p);
  }
  std::ranges::sort(tests);
  return tests;
}

struct Totals {
  int passed = 0, failed = 0, skipped = 0, blessed = 0;
  std::map<std::string, std::pair<int, int>> perSuite;  // suite -> (passed, failed)
  std::set<std::string> used;                           // the expectation files the tests named

  void add(const fs::path& path, const std::string& revision, const Outcome& o) {
    const std::string label = path.generic_string() + (revision.empty() ? "" : " [" + revision + "]");
    auto& [good, bad] = perSuite[path.parent_path().generic_string()];
    switch (o.kind) {
      case Outcome::Pass: ++passed, ++good; break;
      case Outcome::Skip:
        ++skipped;
        std::cout << "skip  " << label << "\n" << o.detail;
        break;
      case Outcome::Fail:
        ++failed, ++bad;
        std::cout << "FAIL  " << label << "\n" << o.detail;
        break;
    }
  }
  // Expectation files no test names are stale: a renamed or deleted test left them behind.
  void checkStale(bool bless) {
    for (const auto& entry : fs::recursive_directory_iterator("tests")) {
      const std::string ext = entry.path().extension().string();
      if ((ext != ".golden" && ext != ".stderr") || used.contains(entry.path().string())) continue;
      if (bless) {
        fs::remove(entry.path());
        ++blessed;
      } else {
        ++failed;
        std::cout << "FAIL  " << entry.path().generic_string()
                  << "\n    stale expectation file: no test produces it (delete it, or run --bless)\n";
      }
    }
  }
  // For another process: what it has counted, and its output, which is this one's standard output.
  std::string packed() const {
    std::string s = std::format("{} {} {} {}\n", passed, failed, skipped, blessed);
    for (const std::string& file : used) s += file + "\n";
    return s;
  }
  // ... of one test file.
  void add(const fs::path& path, const std::string& packed) {
    const std::vector<std::string> lines = splitLines(packed);
    int n[4] = {};
    if (lines.empty() || std::sscanf(lines[0].c_str(), "%d %d %d %d", &n[0], &n[1], &n[2], &n[3]) != 4)
      return add(path, "", fail("    the test ended before its result was there: the compiler has crashed\n"));
    passed += n[0], failed += n[1], skipped += n[2], blessed += n[3];
    auto& [good, bad] = perSuite[path.parent_path().generic_string()];
    good += n[0], bad += n[1];
    used.insert(lines.begin() + 1, lines.end());
  }
  void print(bool bless) const {
    for (const auto& [suite, counts] : perSuite)
      std::cout << std::format("{:<22} {:>3} passed{}\n", suite, counts.first,
                               counts.second ? std::format(", {} FAILED", counts.second) : "");
    std::cout << std::format("{} passed, {} failed, {} skipped", passed, failed, skipped);
    if (bless) std::cout << std::format(", {} expectation file(s) rewritten", blessed);
    std::cout << "\n";
  }
};

struct Command {
  Config cfg;
  bool exeVsRun = false;
  std::string route = "run", only;  // --cases, --case: of the files with many programs
};

// One revision of a test.
Outcome runTest(const Command& cmd, const fs::path& path, const TestSpec& t, const std::string& rev, Totals& totals) {
#ifndef __x86_64__
  if (std::ranges::any_of(t.args, [](const std::string& a) { return a.starts_with("--target-cpu=x86-64"); })) {
    for (const auto& entry : fs::directory_iterator(path.parent_path()))  // its expectation files are not stale
      if (entry.path().filename().string().starts_with(path.stem().string() + "."))
        totals.used.insert(entry.path().string());
    return {Outcome::Skip, "    code for an x86-64 processor: this is another one\n"};
  }
#endif
  const Config& cfg = cmd.cfg;
  std::set<std::string>& used = totals.used;
  int& blessed = totals.blessed;
  if (!t.input.empty() && !std::freopen(t.input.c_str(), "r", stdin)) return fail("    cannot read " + t.input + "\n");
  if (t.check == "golden") return runGolden(cfg, path, t, rev, used, blessed);
  if (t.check == "ui") return runUi(cfg, path, t, rev, used, blessed);
  if (t.check == "filecheck") return runFileCheck(path, t);
  if (t.check == "numeric") return runNumeric(path, t);
  if (t.check == "backend") return runBackend(path, t);
  if (t.check == "osdi") return runOsdi(cfg, path, t, rev, used, blessed);
  if (t.check == "run") return runProgram(cfg, path, t, rev, used, blessed);
  if (t.check == "vpi") return runVpi(cfg, path, t, rev, used, blessed);
  if (t.check == "cases") return runCases(path, t, cmd.route, cmd.only);
  return fail("    unknown `//@ check: " + t.check + "`\n");
}

void runFile(const Command& cmd, const fs::path& path, Totals& totals) {
  if (path.extension() == ".inc") return totals.add(path, "", runIncremental(path));
  const std::string source = readFile(path);
  const TestSpec base = parseSpec(source, "");
  if (!base.any)
    return totals.add(path, "", fail("    no `//@` directives: say how this test is checked (see tests/README.md)\n"));
  if (base.revisions.empty()) return totals.add(path, "", runTest(cmd, path, base, "", totals));
  for (const std::string& rev : base.revisions)
    totals.add(path, rev, runTest(cmd, path, parseSpec(source, rev), rev, totals));
}

void runBesideEachOther(const Command& cmd, const std::vector<fs::path>& tests, Totals& totals) {
  const fs::path results = fs::temp_directory_path() / std::format("vera-test-results-{}", getpid());
  fs::create_directories(results);
  inProcesses(tests.size(), [&](size_t i) {
    const std::string name = (results / std::to_string(i)).string();
    if (!std::freopen((name + ".out").c_str(), "w", stdout)) return;
    const ScratchRoot scratch;  // its own: a test may write files
    Totals own;
    runFile(cmd, tests[i], own);
    writeFile(name, own.packed());
  });
  for (size_t i = 0; i < tests.size(); ++i) {
    const std::string name = (results / std::to_string(i)).string();
    std::cout << readFile(name + ".out");
    totals.add(tests[i], readFile(name));
  }
  fs::remove_all(results);
}

constexpr const char* kUsage =
    "usage: vera-test [--root <project dir>] [--filter <substring>] [--bless] [--list]\n"
    "       vera-test --cases run|exe|lib|static|osdi [--case <substring>] [--root ...] [--filter ...]\n"
    "       vera-test --exe-vs-run [--root <project dir>] [--filter <substring>]\n"
    "       vera-test --kernel-vs-machine [compiler options] file\n";

bool parseCommand(const std::vector<std::string>& args, Command& out) {
  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    std::string* value = nullptr;
    if (a == "--bless")
      out.cfg.bless = true;
    else if (a == "--list")
      out.cfg.list = true;
    else if (a == "--exe-vs-run")
      out.exeVsRun = true;
    else if (a == "--root")
      value = &out.cfg.root;
    else if (a == "--filter")
      value = &out.cfg.filter;
    else if (a == "--case")
      value = &out.only;
    else if (a == "--cases")
      value = &out.route;
    else
      return false;
    if (value && ++i == args.size()) return false;
    if (value) *value = args[i];
  }
  if (std::ranges::contains(args, "--cases") && out.cfg.filter.empty()) out.cfg.filter = "tests/lrm/";
  return true;
}
}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string> args(argv + 1, argv + argc);
  if (!args.empty() && args[0] == "--kernel-vs-machine")
    return kernelVsMachineMain(std::vector<std::string>(args.begin() + 1, args.end()));
  Command cmd;
  if (!parseCommand(args, cmd)) {
    std::cerr << kUsage;
    return 2;
  }
  if (cmd.exeVsRun) return exeVsRunMain(argv[0], cmd.cfg);
  // Run from the project root so that every path in every expectation file is relative.
  if (chdir(cmd.cfg.root.c_str()) != 0 || !fs::exists("tests")) {
    std::cerr << "vera-test: `" << cmd.cfg.root << "` is not the project root (no tests/ directory)\n";
    return 2;
  }
  std::vector<fs::path> tests = findTests();
  std::erase_if(tests, [&](const fs::path& p) { return !p.generic_string().contains(cmd.cfg.filter); });
  Totals totals;
  if (cmd.cfg.list) {
    for (const fs::path& path : tests) std::cout << path.generic_string() << "\n";
  } else if (cmd.route != "run") {  // (the programs of each file are compiled beside each other)
    const ScratchRoot scratch;      // ... but not in it: a test may write files
    for (const fs::path& path : tests) runFile(cmd, path, totals);
  } else {
    runBesideEachOther(cmd, tests, totals);
  }
  if (cmd.cfg.list) return 0;
  if (cmd.cfg.filter.empty()) totals.checkStale(cmd.cfg.bless);
  totals.print(cmd.cfg.bless);
  return totals.failed ? 1 : 0;
}
