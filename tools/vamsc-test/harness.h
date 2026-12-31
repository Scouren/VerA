// What every check of vamsc-test needs: the description of a test, the result of one, files, and the
// comparison with an expectation file. One file per kind of check: text.cpp, kernels.cpp, programs.cpp,
// incremental.cpp, cases.cpp, routes.cpp; main.cpp finds the tests and calls them.
#pragma once
#include <unistd.h>

#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "vams/driver/compilation.h"

namespace fs = std::filesystem;
using namespace vams;

struct Config {
  std::string root = ".";
  std::string filter;
  bool bless = false, list = false;
};

struct Outcome {
  enum Kind { Pass, Fail, Skip } kind = Pass;
  std::string detail;
};
Outcome fail(std::string why);

// ---- text -------------------------------------------------------------------------------------
std::string readFile(const fs::path& p, bool* ok = nullptr);
void writeFile(const fs::path& p, const std::string& text);
std::vector<std::string> splitLines(const std::string& s);
std::vector<std::string> splitWords(std::string_view s);
std::string trim(std::string_view s);
// The first lines where the two differ.
std::string diffText(const std::string& expected, const std::string& actual);

// ---- the test description parsed from `//@` lines -------------------------------------------
struct Annotation {
  uint32_t line = 0;   // 0 = anywhere (`//~?`)
  bool error = false;  // ERROR or WARN
  std::string code, text, revision;
  bool matched = false;
};
struct TestSpec {
  std::string check, stage, dump, eval, run, input;
  std::vector<std::string> args, revisions;
  int exitCode = -1;
  std::vector<Annotation> annotations;
  struct Check {
    enum Kind { Plain, Next, Not } kind;
    std::string pattern;
  };
  std::vector<Check> checks;
  bool any = false;            // has `//@` directives at all
  bool anyAnnotation = false;  // has `//~` annotations in some revision
};

// Parses the directives that apply to `revision` ("" = no revisions).
TestSpec parseSpec(const std::string& source, const std::string& revision);
// The compiler's options for a test; every test verifies the IR after each pass.
std::expected<Options, std::string> optionsFor(const std::string& path, const TestSpec& t);
std::string evalPoint(const TestSpec& t);  // `//@ eval:` as --eval takes it

bool isTestSource(const fs::path& path);  // by its extension

// The working directory of the tests: a scratch one with a link to every entry of the project
// root (the current directory), so that paths relative to the root work and what a test writes
// ($fopen, $dumpfile) does not land there.
struct ScratchRoot {
  fs::path root = fs::current_path(), dir = fs::temp_directory_path() / std::format("vamsc-test-cwd-{}", getpid());
  ScratchRoot() {
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (const auto& entry : fs::directory_iterator(root))
      fs::create_symlink(entry.path(), dir / entry.path().filename());
    fs::current_path(dir);
  }
  ~ScratchRoot() {
    std::error_code ignored;
    fs::current_path(root, ignored);
    fs::remove_all(dir, ignored);  // the links, not what they name
  }
  ScratchRoot(const ScratchRoot&) = delete;
  ScratchRoot& operator=(const ScratchRoot&) = delete;
};

// ---- expectation files ------------------------------------------------------------------------
// Compares `actual` with the file, or rewrites the file under --bless.
Outcome compareOrBless(const Config& cfg, const fs::path& expectedPath, const std::string& actual,
                       std::set<std::string>& used, int& blessed);
fs::path expectationPath(const fs::path& test, const std::string& revision, const std::string& kind);

// ---- processes ----------------------------------------------------------------------------------
// fn(0) to fn(n - 1), each in a process of its own (the compiler may crash, or change what belongs to the process), as
// many at a time as there are processors, or $VAMSC_TEST_JOBS; within such a process, one after the other. What they
// find they leave in files.
void inProcesses(size_t n, const std::function<void(size_t)>& fn);

// ---- programs ---------------------------------------------------------------------------------
// std::system, but with the `sh` of the PATH: where /bin is a file system in user space (envfs, on NixOS), tests that all
// start /bin/sh wait for each other.
int runInShell(const std::string& command);
int exitStatus(int waitStatus);
bool haveLinker();               // a C compiler driver (`cc`) on the path
extern const Outcome kNoLinker;  // what a test that needs one gives without it

// Are two results of the same computation the same number? NaN equals NaN and an infinity only itself;
// otherwise the difference is judged against `scale`, which is at least as large as either value (pass the
// sum of the magnitudes of the terms of a sum, so that cancellation is judged against what was cancelled).
bool sameValue(double got, double want, double scale, double tolerance = 1e-9);

// ---- the checks -------------------------------------------------------------------------------
Outcome runGolden(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                  std::set<std::string>& used, int& blessed);
Outcome runUi(const Config& cfg, const fs::path& path, TestSpec t, const std::string& rev, std::set<std::string>& used,
              int& blessed);
Outcome runFileCheck(const fs::path& path, const TestSpec& t);
Outcome runNumeric(const fs::path& path, const TestSpec& t);
Outcome runBackend(const fs::path& path, const TestSpec& t);
Outcome runOsdi(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                std::set<std::string>& used, int& blessed);
Outcome runProgram(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                   std::set<std::string>& used, int& blessed);
Outcome runVpi(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
               std::set<std::string>& used, int& blessed);
Outcome runIncremental(const fs::path& path);
Outcome runCases(const fs::path& path, const TestSpec& t, const std::string& route, const std::string& only);
int kernelVsMachineMain(std::vector<std::string> args);        // --kernel-vs-machine
int exeVsRunMain(const std::string& self, const Config& cfg);  // --exe-vs-run
