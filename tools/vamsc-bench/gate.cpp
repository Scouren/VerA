#include "gate.h"
#include "osdi_iterate.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <unistd.h>
#ifdef __linux__
#include <csignal>
#include <sys/ptrace.h>
#include <sys/wait.h>
#endif

#if __has_include(<valgrind/callgrind.h>)
#include <valgrind/callgrind.h>
#define VAMS_COUNTS_INSTRUCTIONS 1
#else
#define CALLGRIND_ZERO_STATS
#define CALLGRIND_DUMP_STATS_AT(name)
#define VAMS_COUNTS_INSTRUCTIONS 0
#endif

#include "sources.h"
#include "vams/backend/llvm_c.h"
#include "vams/driver/compilation.h"

// Every malloc of the process, the C++ operators' included: the C library's allocator with a
// counter in front. Not with a sanitizer, which brings its own.
#if defined(__GLIBC__) && !defined(VAMS_SANITIZE)
#define VAMS_COUNTS_ALLOCATIONS 1
static std::atomic<uint64_t> allocations;
extern "C" {
void* __libc_malloc(size_t);
void* __libc_calloc(size_t, size_t);
void* __libc_realloc(void*, size_t);
void* malloc(size_t n) {
  allocations.fetch_add(1, std::memory_order_relaxed);
  return __libc_malloc(n);
}
void* calloc(size_t n, size_t size) {
  allocations.fetch_add(1, std::memory_order_relaxed);
  return __libc_calloc(n, size);
}
void* realloc(void* p, size_t n) {
  allocations.fetch_add(1, std::memory_order_relaxed);
  return __libc_realloc(p, n);
}
}
#else
#define VAMS_COUNTS_ALLOCATIONS 0
static std::atomic<uint64_t> allocations;
#endif

namespace vams::bench {
namespace {

namespace fs = std::filesystem;

#if defined(__clang__)
const std::string kCompiler = "clang" + std::to_string(__clang_major__);
#else
const std::string kCompiler = "gcc" + std::to_string(__GNUC__);
#endif

Options optionsFor(const std::string& name, std::string source) {
  Options o;
  o.inputs = {name};
  o.hasSourceText = true;
  o.sourceText = std::move(source);
  o.includeDirs = {VAMS_STDLIB_DIR};
  o.passes.verifyResult = false;  // what a development build checks is not what is counted
  return o;
}

// ---- the counted process --------------------------------------------------------------------------
struct Section {
  std::string name;
  uint64_t before = 0;
  explicit Section(std::string n) : name(std::move(n)) {}
  void begin() {
    before = allocations.load();
    CALLGRIND_ZERO_STATS;
  }
  void end() {
    CALLGRIND_DUMP_STATS_AT(name.c_str());
    std::printf("%s %llu\n", name.c_str(), static_cast<unsigned long long>(allocations.load() - before));
  }
};

bool failed(const std::string& workload, const std::string& why) {
  std::cerr << "vamsc-bench: the source of `" << workload << "` does not compile:\n" << why.substr(0, 2000);
  return false;
}

// lex .. opt, a section per stage. Stages that do nothing for this source are left out.
bool countStages(const std::string& workload, const std::string& file, std::string source) {
  Options o = optionsFor(file, std::move(source));
  o.stopAfter = Stage::Opt;
  Compilation c(o);
  std::unique_ptr<Section> open;
  c.onStage = [&](Stage s, bool begin) {
    if (begin) {
      open = std::make_unique<Section>(workload + "/" + std::string(kStageNames[idx(s)]));
      open->begin();
    } else {
      open->end();
    }
  };
  runPipeline(c, nullptr);
  if (!c.diags.hasErrors()) return true;
  std::string err;
  renderCompilationDiagnostics(c, RenderOptions{}, true, err);
  return failed(workload, err);
}

// scale.<shape>: the front end of a design of n and of 4 n parts, or all up to LLVM. Held to each other (linear), not to a baseline.
constexpr std::string_view kScale = "scale.";
bool countScale(const std::string& shape, size_t n, bool kernels) {
  bool ok = true;
  for (size_t parts : {n, 4 * n}) {
    const std::string name = std::string(kScale) + shape + "/" + (parts == n ? "1" : "4");
    Options o = optionsFor(shape + ".vams", scaleSource(shape, parts));
    if (kernels)
      o.dump = "llvm";
    else
      o.stopAfter = Stage::Opt;
    Compilation c(o);
    Section s(name);
    s.begin();
    runPipeline(c, nullptr);
    s.end();
    std::string err;
    if (c.diags.hasErrors()) renderCompilationDiagnostics(c, RenderOptions{}, true, err), ok = failed(name, err);
  }
  return ok;
}
// Takes the counts of countScale out of `counts`. False if one is not linear in the parts.
bool linear(std::map<std::string, double>& counts) {
  std::string worse;
  for (auto at = counts.begin(); at != counts.end();) {
    if (at->first.find(' ') == std::string::npos || !at->first.substr(at->first.find(' ') + 1).starts_with(kScale)) {
      ++at;
      continue;
    }
    const auto four = std::next(at);  // ".../1", ".../4"
    const double ratio = four->second / at->second;
    std::cout << std::format("{}: {:.0f} for four times {:.0f}, {:.1f} times\n",
                             at->first.substr(0, at->first.size() - 2), four->second, at->second, ratio);
    if (ratio > 5.0) worse += "  " + at->first + "\n";
    at = counts.erase(at, std::next(four));
  }
  if (!worse.empty()) std::cout << "NOT LINEAR (four times the design, more than five times the work):\n" << worse;
  return worse.empty();
}

// The whole of `vamsc --run`.
bool countRun(const std::string& workload, const std::string& file, std::string source) {
  Options o = optionsFor(file, std::move(source));
  o.run = true;
  o.stopAfter = Stage::Lower;
  std::string out, err;
  Section s(workload + "/run");
  s.begin();
  int status = runCompiler(o, out, err);
  s.end();
  return status == 0 || failed(workload, err);
}

using Counts = std::map<std::string, double>;

// Instructions per OSDI iterate of the models in `from`: each library is built here, and a child that calls it is
// single-stepped (ptrace) through a few iterates. Exact, whatever the instructions are; valgrind knows neither
// AVX-512 nor every encoding of AVX that LLVM uses.
constexpr int kIterates = 8;
constexpr const char* kKinds[] = {"dc", "tran"};
bool osdiCounts(const fs::path& from, Counts& counts, std::string& skipped) {
#ifdef __linux__
  const fs::path to = fs::temp_directory_path() / ("vamsc-gate-osdi-" + std::to_string(getpid()));
  fs::create_directories(to);
  bool ok = true;
  for (const auto& entry : fs::directory_iterator(from)) {
    const std::string stem = entry.path().stem().string(), library = (to / (stem + ".osdi")).string();
    std::string out, err;
    auto options =
        parseArgs(std::vector<std::string>{"--emit=osdi", "--target-cpu=x86-64-v3", "--no-cache", "-j1", "-w", "-I",
                                           VAMS_STDLIB_DIR, "-o", library, entry.path().string()});
    if (!options || runCompiler(*options, out, err) != 0) {
      ok = failed("osdi/" + stem, options ? err : options.error());
      continue;
    }
    std::cout.flush();
    const pid_t child = fork();
    if (child == 0) {
      if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) _exit(3);
      std::string why;
      raise(SIGUSR1), raise(SIGUSR1);  // what the marks themselves take
      const bool done = osdiIterates(
          library, kIterates,
          [](const char*, const std::function<void()>& run) {
            raise(SIGUSR1);
            run();
            raise(SIGUSR1);
          },
          why);
      if (!done) std::cerr << "vamsc-bench: osdi/" << stem << ": " << why << "\n";
      _exit(done ? 0 : 1);
    }
    int status = 0, marks = 0;
    uint64_t steps[1 + std::size(kKinds)] = {};
    while (waitpid(child, &status, 0) == child && WIFSTOPPED(status)) {
      const int signal = WSTOPSIG(status);
      if (signal == SIGUSR1) ++marks;
      const bool counting = (marks & 1) != 0 && size_t(marks) / 2 < std::size(steps);
      if (counting) ++steps[marks / 2];
      if (ptrace(counting ? PTRACE_SINGLESTEP : PTRACE_CONT, child, nullptr,
                 signal == SIGUSR1 || signal == SIGTRAP ? 0 : signal) != 0)
        break;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 3) {
      skipped = "instructions per OSDI iterate (this process may not trace another)";
      break;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || marks != 2 * int(std::size(steps))) {
      ok = failed("osdi/" + stem, "the counted run failed");
      continue;
    }
    for (size_t k = 0; k < std::size(kKinds); ++k)
      counts["osdi/" + stem + "/" + kKinds[k]] = double(steps[k + 1] - steps[0]) / kIterates;
  }
  std::error_code ignored;
  fs::remove_all(to, ignored);
  return ok;
#else
  skipped = "instructions per OSDI iterate (needs Linux's ptrace)";
  return true;
#endif
}

// ---- LLVM IR ----------------------------------------------------------------------------------------

// Instructions per function of an IR dump: the lines of a body that are indented by two spaces.
void countIr(const std::string& ir, const std::string& prefix, Counts& counts) {
  std::istringstream in(ir);
  std::string line, function;
  while (std::getline(in, line)) {
    if (line.starts_with("define ")) {
      size_t a = line.find('@') + 1;
      function = prefix + line.substr(a, line.find('(', a) - a);
      counts[function] += 0;
    } else if (line == "}") {
      function.clear();
    } else if (!function.empty() && line.size() > 2 && line.starts_with("  ") && line[2] != ' ' && line[2] != ']') {
      ++counts[function];
    }
  }
}

bool irCounts(const std::string& dir, Counts& counts) {
  std::vector<std::pair<fs::path, std::string>> sources;
  for (const auto& entry : fs::directory_iterator(dir + "/ir")) {
    std::ifstream in(entry.path());
    std::ostringstream text;
    text << in.rdbuf();
    sources.emplace_back(entry.path(), text.str());
  }
  sources.emplace_back("ladder200.va",
                       ladderSource(200));  // a hierarchy: its instances share their kernels (src/backend/reroll.h)
  std::ranges::sort(sources);
  for (const auto& [path, text] : sources)
    for (const char* dump : {"llvm", "llvm-opt"}) {
      Options o = optionsFor(path.filename().string(), text);
      o.dump = dump;
      o.codegen.cpu = "x86-64-v3";  // the same code on every machine
      Compilation c(o);
      runPipeline(c, nullptr);
      if (c.diags.hasErrors()) {
        std::string err;
        renderCompilationDiagnostics(c, RenderOptions{}, true, err);
        return failed(path.string(), err);
      }
      countIr(c.output, path.stem().string() + (dump == std::string("llvm") ? "/emitted/" : "/optimised/"), counts);
    }
  return true;
}

// ---- the parent -------------------------------------------------------------------------------------
std::string runCommand(const std::string& command, int& status) {
  std::string out;
  std::FILE* p = popen(command.c_str(), "r");
  if (!p) return status = -1, out;
  char buffer[4096];
  while (size_t n = std::fread(buffer, 1, sizeof buffer, p)) out.append(buffer, n);
  status = pclose(p);
  return out;
}

// "instructions <section>" and "allocations <section>".
bool processCounts(const std::string& self, Counts& counts, std::string& skipped) {
  int status = 0;
  bool instructions = VAMS_COUNTS_INSTRUCTIONS;
  if (!VAMS_COUNTS_ALLOCATIONS) {
    skipped = "instructions and allocations (a sanitizer, or not glibc)";
    return true;
  }
  if (instructions) {
    runCommand("valgrind --version 2>/dev/null", status);
    instructions = status == 0;
  }
  if (!instructions) skipped = "instructions (needs valgrind, and valgrind/callgrind.h when this program is built)";
  fs::path dir = fs::temp_directory_path() / ("vamsc-gate-" + std::to_string(getpid()));
  fs::remove_all(dir);
  fs::create_directories(dir);
  const std::string log = (dir / "log").string();
  std::string command = "'" + self + "' --count";
  if (instructions)
    command = "valgrind --tool=callgrind --callgrind-out-file='" + (dir / "out").string() + "' " + command;
  std::istringstream lines(runCommand(command + " 2>'" + log + "'", status));
  std::string name;
  for (double n; lines >> name >> n;) counts["allocations " + name] = n;
  bool ok = status == 0;
  if (!ok)
    std::cerr << "vamsc-bench: the counted run failed: " << command << "\n" << std::ifstream(log).rdbuf() << "\n";
  // One file per section: `desc: Trigger: Client Request: <name>` and `totals: <n>`.
  for (const auto& entry : fs::directory_iterator(dir)) {
    std::ifstream in(entry.path());
    std::string line, section;
    double total = 0;
    while (std::getline(in, line)) {
      constexpr std::string_view kDesc = "desc: Trigger: Client Request: ", kTotals = "totals: ",
                                 kSummary = "summary: ";
      if (line.starts_with(kDesc))
        section = line.substr(kDesc.size());
      else if (line.starts_with(kTotals))
        total = std::stod(line.substr(kTotals.size()));
      else if (line.starts_with(kSummary))
        total = std::stod(line.substr(kSummary.size()));
    }
    if (!section.empty()) counts["instructions " + section] = total;
  }
  fs::remove_all(dir);
  return ok;
}

std::string describe(const std::string& name, double was, double now) {
  return std::format("  {:<58} {:>12.0f} -> {:>12.0f}  {:+.1f} %\n", name, was, now,
                     was > 0 ? (now - was) / was * 100 : 100.0);
}

// Compares with (or writes) one baseline file. True when nothing regressed.
bool judge(const GateOptions& o, const std::string& file, const std::string& what, const Counts& counts) {
  if (counts.empty()) return true;
  if (o.write) {
    std::ofstream out(file);
    out << "# " << what << ", written by `vamsc-bench --write-baseline " << o.dir << "` (tools/vamsc-bench/gate.h)\n";
    for (const auto& [name, n] : counts) out << name << " " << std::format("{:.0f}", n) << "\n";
    std::cout << "wrote " << file << " (" << counts.size() << " counts)\n";
    return true;
  }
  std::ifstream in(file);
  if (!in) {
    std::cout << "skipped: " << what << ": no " << file << " (vamsc-bench --write-baseline " << o.dir << ")\n";
    return true;
  }
  Counts baseline;
  for (std::string line; std::getline(in, line);)
    if (size_t space = line.rfind(' '); !line.starts_with("#") && space != std::string::npos)
      baseline[line.substr(0, space)] = std::stod(line.substr(space + 1));
  std::string worse, better, changed;
  size_t compared = 0;
  double sum = 0;
  for (const auto& [name, was] : baseline) {
    auto now = counts.find(name);
    if (now == counts.end()) {
      if (!name.starts_with("instructions ")) changed += "  gone: " + name + "\n";  // (valgrind may be missing here)
      continue;
    }
    ++compared;
    // Small counts change by a few for reasons that do not matter.
    const double slack = name.starts_with("instructions ") ? 20000 : 16, change = now->second - was;
    sum += was > 0 && now->second > 0 ? std::log(now->second / was) : 0;
    if (change > slack && change * 100 > was * o.maxRegression) worse += describe(name, was, now->second);
    if (-change > slack && -change * 100 > was * o.maxRegression) better += describe(name, was, now->second);
  }
  for (const auto& [name, n] : counts)
    if (!baseline.count(name)) changed += "  new:  " + name + "\n";
  std::cout << std::format("{}: {} counts against {}, {:+.2f} % on average\n", what, compared,
                           fs::path(file).filename().string(),
                           compared ? (std::exp(sum / double(compared)) - 1) * 100 : 0.0);
  if (!better.empty())
    std::cout << "better by more than " << o.maxRegression << " % (record it: --write-baseline):\n" << better;
  if (!changed.empty()) std::cout << "not the same set of counts (--write-baseline):\n" << changed;
  if (!worse.empty()) std::cout << "REGRESSION, more than " << o.maxRegression << " %:\n" << worse;
  return worse.empty();
}

}  // namespace

int countWorkloads() {
  bool ok = countStages("models", "models.va", modelsSource(10000));
  ok &= countStages("wide", "wide.va", wideSource(1000));
  ok &= countStages("ladder", "ladder.va", ladderSource(500));
  ok &= countStages("generate", "generate.va", generateSource(250));
  ok &= countStages("tree", "tree.va", treeSource(8, 3));
  ok &= countStages("spice", "spice.va", spiceSource(300));
  ok &= countStages("mixed", "mixed.vams", mixedSource(200));
  ok &= countStages("mixed800", "mixed800.vams",
                    mixedSource(800));  // four times as many: about four times the counts, or something is quadratic
  ok &= countScale("conditions", 250, true) && countScale("sources", 250, true);
  ok &= countScale("array", 1000, false) && countScale("tops", 500, false);
  ok &= countRun("mixed", "mixed.vams", mixedSource(20));
  ok &= countRun("analog", "analog.va", runSource(200));
  ok &= countRun("stages", "stages.v", stagesSource(1000));
  return ok ? 0 : 1;
}

int runGate(const GateOptions& o, const std::string& self) {
  Counts process, osdi, ir;
  unsigned llvm = 0, minor = 0, patch = 0;
  LLVMGetVersion(&llvm, &minor, &patch);
  std::string skipped;
  std::string untraced;
  bool ok = processCounts(self, process, skipped);
  ok = ok && osdiCounts(o.dir + "/ir", osdi, untraced) && irCounts(o.dir, ir);
  if (!untraced.empty()) std::cout << "skipped: " << untraced << "\n";
  if (!skipped.empty()) std::cout << "skipped: " << skipped << "\n";
  ok &= linear(process);
  ok &= judge(o, o.dir + "/counts-" + VAMS_BUILD_TYPE + "-" + kCompiler + ".txt",
              "instructions and allocations per stage", process);
  ok &= judge(o, o.dir + "/osdi-" + VAMS_BUILD_TYPE + "-llvm" + std::to_string(llvm) + ".txt",
              "instructions per OSDI iterate", osdi);
  ok &= judge(o, o.dir + "/ir-llvm" + std::to_string(llvm) + ".txt", "LLVM instructions per kernel", ir);
  return ok ? 0 : 1;
}

}  // namespace vams::bench
