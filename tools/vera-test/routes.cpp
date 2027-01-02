// Every source that runs, through `vera --run` and through the compiled routes.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <iostream>
#include <map>
#include <thread>

#include "harness.h"

// A transcript with the text of each point (what the model printed, the warnings) moved
// behind the point's numbers, where an OSDI host prints it (runtime/vams_tb_lib.cpp).
static std::string osdiOrder(const std::string& t) {
  std::string out, numbers, text;
  auto flush = [&] {
    out += numbers + text;
    numbers.clear(), text.clear();
  };
  size_t at = 0;
  while (at < t.size()) {
    size_t end = t.find('\n', at);
    std::string line = t.substr(at, end == std::string::npos ? std::string::npos : end + 1 - at);
    at = end == std::string::npos ? t.size() : end + 1;
    if (line.starts_with("--- point") || line.starts_with("=== ")) {
      flush();
      out += line;
    } else if (line.starts_with("  x[") || line.starts_with("  t = ") || line.starts_with("  res[") ||
               line.starts_with("    d res[")) {
      numbers += line;
    } else {
      text += line;
    }
  }
  flush();
  return out;
}

namespace {
std::string quote(const std::string& w) {
  std::string q = "'";
  for (char c : w) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return q + "'";
}

struct Counts {
  int same = 0, differ = 0, skipped = 0, expected = 0, stale = 0;
  void operator+=(const Counts& r) {
    same += r.same, differ += r.differ, skipped += r.skipped, expected += r.expected, stale += r.stale;
  }
};
struct Transcript {
  int status = 0;
  std::string out, err;
  bool operator==(const Transcript&) const = default;
};
// What every source is compared under: the compiler, the project's root, the known differences
// (source, or `lib:source`, `osdi:source` -> why).
struct Setting {
  std::string vera;
  fs::path root;
  std::map<std::string, std::string> known;
};

// One source through all routes, in a scratch directory of its own.
struct Source {
  const Setting& setting;
  const fs::path& path;
  fs::path dir;
  Counts count{};
  std::string report{};

  std::string name = path.generic_string(), file = quote((setting.root / path).string());
  std::string compiler{}, params{}, input{};  // `vera` with the source's options; the program's; its standard input
  Transcript reference{};

  void check();
  bool readArguments(const TestSpec& t);
  Transcript shell(const std::string& where, const std::string& command) const;
  Transcript program(const std::string& environment, const std::string& arguments) const {
    return shell("exe", environment + "./model" + params + arguments + input);
  }
  void judge(const std::string& via, const Transcript& got, const Transcript& want, const std::string& what);
  void digitalVariants();
  void libraries();
  void coreDevice();
  void digitalFile();
  void mixedRounds(const std::string& source);
};

// The compiler's and the program's part of `//@ args:`; false: they ask for an output, not a run.
bool Source::readArguments(const TestSpec& t) {
  compiler = quote(setting.vera) + " -I " + quote((setting.root / "stdlib").string()) + " --color=never";
  input = " < " + (t.input.empty() ? "/dev/null" : quote((setting.root / t.input).string()));
  for (size_t i = 0; i < t.args.size(); ++i) {
    const std::string& a = t.args[i];
    if (a.starts_with("--emit")) return false;
    if (a == "--param" && i + 1 < t.args.size()) {
      params += " " + quote(a) + " " + quote(t.args[++i]);
    } else if (a.starts_with("--param=")) {
      params += " " + quote(a);
    } else if (a != "--run" && !a.starts_with("--vpi") && !a.starts_with("--stop-after") && !a.starts_with("--dump")) {
      // A path of the tree is written from the root; the runs have their own directories.
      const size_t eq = a.starts_with("-") ? a.find('=') + 1 : 0;
      std::error_code ec;
      const bool isPath = a.find('/', eq) != std::string::npos && fs::exists(setting.root / a.substr(eq), ec);
      compiler += " " + quote(isPath ? a.substr(0, eq) + (setting.root / a.substr(eq)).string() : a);
    }
  }
  return true;
}

Transcript Source::shell(const std::string& where, const std::string& command) const {
  const fs::path in = dir / where;
  const std::string line = std::format("cd {} && {{ {}; }} > out.txt 2> err.txt", quote(in.string()), command);
  const int status = exitStatus(runInShell(line));
  return {status, readFile(in / "out.txt"), readFile(in / "err.txt")};
}

// `via` is "" for the program's own model, "lib:" / "osdi:" for the library routes; a known
// difference is listed under that prefix and the source's name.
void Source::judge(const std::string& via, const Transcript& got, const Transcript& want, const std::string& what) {
  const bool listed = setting.known.contains(via + name);
  if (got == want) {
    ++count.same;
    if (!listed) return;
    ++count.stale;
    report += "STALE " + via + name + ": listed in tests/exe_vs_run.known, but " + what +
              " and --run agree now (remove the line)\n";
  } else if (listed) {
    ++count.expected;
  } else {
    ++count.differ;
    auto head = [](const std::string& s) {
      return s.size() > 1500 ? s.substr(0, 1500) + "...\n" : s;
    };
    report += std::format("DIFF  {}{}\n--- {} (status {})\n{}{}--- vera --run (status {})\n{}{}", via, name, what,
                          got.status, head(got.out), head(got.err), want.status, head(want.out), head(want.err));
  }
}

// A Verilog program again with two threads; a large design (tests/bench/rtl) also compiled
// without the static schedule, as the event queue alone runs it.
void Source::digitalVariants() {
  judge("threads:", program("VERA_DIG_THREADS=2 ", ""), reference, "the program with two threads");
  if (!name.starts_with("tests/bench/")) return;
  Transcript t = shell("exe", "VERA_DIG_PLAN=0 " + compiler + " --emit=exe -o model " + file);
  if (t.status == 0) t = program("VERA_DIG_PLAN=0 ", "");
  judge("events:", t, reference, "the program without the static schedule");
}

// The two libraries of an analog testbench or a split Verilog-AMS design, loaded by the program with
// --device and driven through the device contract and through OSDI. `plain` is the contract library
// as a user builds it, without --testbench-device: of a design with a digital half, whose instances
// do not depend on what the testbench asks for.
void Source::libraries() {
  bool hasDigitalHalf = false;
  for (const std::string kind : {"lib", "osdi", "plain"}) {
    const bool plain = kind == "plain", osdi = kind == "osdi";
    if (plain && !hasDigitalHalf) continue;
    const std::string library = osdi ? "model.osdi" : "libmodel.so";
    Transcript t = shell("exe", std::format("{} --emit={}{} -o {} {}", compiler, osdi ? "osdi" : "shared",
                                            plain ? "" : " --testbench-device", library, file));
    // An OSDI device is analog only.
    const std::string said = t.out + t.err;
    if (t.status != 0 && osdi &&
        (said.find("the digital half of a mixed-signal design") != std::string::npos ||
         said.find("a Verilog-AMS design without analog modules") != std::string::npos)) {
      hasDigitalHalf = true;
      continue;
    }
    if (t.status == 0) t = program("", " --device=" + (plain ? "lib" : kind) + ":./" + library);
    // Halves that share nothing: the digital one is a model of its own (vams_digital), which this
    // program does not drive (unittests/test_backend.cpp does).
    if (plain && t.err.find("the library has no digital half") != std::string::npos) continue;
    Transcript want = reference;
    if (osdi) t.out = osdiOrder(t.out), want.out = osdiOrder(want.out);
    judge(kind + ":", t, want,
          plain ? "the program through a library built without --testbench-device"
                : "the program through --device=" + kind);
  }
}

// The device of --emit=core, compiled by VerA's own LLVM. What it has no place for is refused by name (VA0908,
// VA0636).
void Source::coreDevice() {
  Transcript t = shell("exe", std::format("{} --emit=core --testbench-device -o model.ll {}", compiler, file));
  if (t.err.contains("error[VA0908]") || t.err.contains("error[VA0902]") || t.err.contains("error[VA0904]") ||
      t.err.contains("error[VA0636]"))
    return;
  if (t.status == 0)
    t = shell("exe", std::format("{} --emit=core --testbench-device --messages -o texts.ll {}", compiler, file));
  std::string error;
  for (const char* part : {"model", "texts"})
    if (t.status == 0 && error.empty())
      writeFile(
          dir / "exe" / (std::string(part) + ".o"),
          coreObject(readFile(dir / "exe" / (std::string(part) + ".ll")), *resolveTarget(CodegenOptions{}), 1, error));
  if (t.status == 0 && error.empty()) t = shell("exe", "c++ -shared -o core.so model.o texts.o -lm");
  if (!error.empty()) t = {1, "", error};
  if (t.status == 0) t = program("", " --device=core:./core.so");
  Transcript want = reference;
  if (t.status == want.status) t.err = want.err = "";
  judge("core:", t, want, "the program through --device=core");
}

// A Verilog design as the digital file of --emit=core (docs/core-mixed.md), driven by a C host. What an instance in a simulator
// cannot have is refused by name.
void Source::digitalFile() {
  const fs::path library = fs::path(setting.vera).parent_path() / "libvamscore.a";
  if (!fs::exists(library)) return;
  Transcript t = shell("exe", compiler + " --emit=core --digital --name=design -o design.ll " + file);
  if (t.err.contains("error[VA0902]")) return;
  const std::string told = t.err;
  std::string error;
  if (t.status == 0)
    writeFile(dir / "exe/design.o",
              coreObject(readFile(dir / "exe/design.ll"), *resolveTarget(CodegenOptions{}), 1, error));
  if (!error.empty()) t = {1, "", error};
  if (t.status == 0)
    t = shell("exe", std::format("cc -std=c11 -O1 -I {} -o turns {} design.o {} -lm",
                                 quote((setting.root / "runtime").string()),
                                 quote((setting.root / "tests/host/turn_run.c").string()), quote(library.string())));
  if (t.status == 0) t = shell("exe", "./turns" + input), t.err = told + t.err;
  Transcript want = reference;
  t.status = t.status != 0, want.status = want.status != 0;
  for (const char* kind : {"\nwarning: `", "\nerror: `"})  // how many there were: a whole run says it at its end
    for (Transcript* each : {&t, &want})
      if (const size_t at = each->err.rfind(kind); at != std::string::npos)
        each->err.erase(at + 1, each->err.find('\n', at + 1) - at);
  judge("turns:", t, want, "the digital file of --emit=core");
}

// A mixed design without ports as the device and the digital file of --emit=core, in a small simulator in C (tests/host/mixed_host.c):
// where the source has a line `// rounds: STOP LONGEST_STEP`.
void Source::mixedRounds(const std::string& source) {
  constexpr std::string_view kLine = "// rounds: ";
  const fs::path library = fs::path(setting.vera).parent_path() / "libvamscore.a";
  const size_t at = source.find(kLine);
  if (at == std::string::npos || !fs::exists(library)) return;
  const std::string how = source.substr(at + kLine.size(), source.find('\n', at) - at - kLine.size());
  Transcript t;
  std::string error, objects;
  for (const char* part : {"", " --digital", " --messages"}) {
    const fs::path text = dir / "exe" / std::format("part{}.ll", objects.size());
    if (t.status == 0)
      t = shell("exe",
                std::format("{} -w --emit=core --name=dut{} -o {} {}", compiler, part, quote(text.string()), file));
    if (t.status || !error.empty()) break;
    writeFile(fs::path(text).replace_extension(".o"),
              coreObject(readFile(text), *resolveTarget(CodegenOptions{}), 1, error));
    objects += " " + quote(fs::path(text).replace_extension(".o").string());
  }
  if (!error.empty()) t = {1, "", error};
  if (t.status == 0)
    t = shell("exe", std::format(
                         "cc -std=c11 -O1 -I {} -o rounds {}{} {} -lm", quote((setting.root / "runtime").string()),
                         quote((setting.root / "tests/host/mixed_host.c").string()), objects, quote(library.string())));
  if (t.status == 0) t = shell("exe", "./rounds " + how);
  judge("rounds:", t, reference, "the device and the digital file of --emit=core");
}

void Source::check() {
  const std::string source = readFile(path);
  const bool verilog = path.extension() == ".v";
  if ((!verilog && source.find("//!") == std::string::npos) || !readArguments(parseSpec(source, ""))) {
    ++count.skipped;
    return;
  }
  fs::remove_all(dir);
  fs::create_directories(dir / "run");
  fs::create_directories(dir / "exe");
  reference = shell("run", compiler + params + " --run " + file + input);
  Transcript t = shell("exe", compiler + " --emit=exe -o model " + file);
  if (t.status == 0) t = program("", "");
  judge("", t, reference, "compiled program");
  if (t.status == 0 && verilog) digitalVariants(), digitalFile();
  if (t.status == 0 && !verilog && t.err.find("not supported by the reference runner") == std::string::npos)
    libraries(), coreDevice(), mixedRounds(source);
  fs::remove_all(dir);
}

std::map<std::string, std::string> knownDifferences() {
  std::map<std::string, std::string> known;
  for (std::string line : splitLines(readFile("tests/exe_vs_run.known"))) {
    line = trim(line);
    if (line.empty() || line[0] == '#') continue;
    const size_t end = line.find_first_of(" \t");
    known[line.substr(0, end)] = end == std::string::npos ? std::string() : trim(line.substr(end));
  }
  return known;
}

std::vector<fs::path> sourcesThatRun(const std::string& filter) {
  std::vector<fs::path> sources;
  for (const char* d : {"tests/run", "tests/backend", "tests/mixed", "tests/vpi", "tests/bench/rtl"})
    for (const auto& entry : fs::recursive_directory_iterator(d)) {
      const std::string name = entry.path().generic_string();
      if (entry.is_regular_file() && isTestSource(entry.path()) && name.find("/inputs/") == std::string::npos &&
          name.find(filter) != std::string::npos)
        sources.push_back(entry.path());
    }
  std::ranges::sort(sources);
  return sources;
}
}  // namespace

// `vera-test --exe-vs-run`: the interpreter and the compiled program print the same.
// A source runs when it is Verilog or has a testbench (`//!` lines); other sources only
// compile (an analog model without a testbench has nothing `--run` could run). The real
// `vera` beside this program is spawned for both, each in a scratch directory of its own
// (a run may write files), with the source's `//@ args:` (without VPI applications: a
// compiled program cannot load one; `--param` goes to the program). A source whose args
// ask for an --emit only compiles. tests/exe_vs_run.known lists the sources known to
// differ, one per line with the reason; a listed source that no longer differs fails too
// (the list is kept exact).
int exeVsRunMain(const std::string& self, const Config& cfg) {
  const std::string vera = fs::absolute(fs::path(self).parent_path() / "vera").string();
  if (chdir(cfg.root.c_str()) != 0 || !fs::exists("tests")) {
    std::cerr << "vera-test: `" << cfg.root << "` is not the project root (no tests/ directory)\n";
    return 2;
  }
  const fs::path root = fs::absolute(".");
  const ScratchRoot scratch;
  const Setting setting{vera, root, knownDifferences()};
  const std::vector<fs::path> paths = sourcesThatRun(cfg.filter);
  const fs::path base = fs::temp_directory_path() / std::format("vera-exe-vs-run-{}", getpid());
  std::vector<Source> sources;
  sources.reserve(paths.size());
  for (size_t i = 0; i < paths.size(); ++i) sources.push_back({setting, paths[i], base / std::to_string(i)});

  // In parallel; what they report is printed in the order of the sources.
  unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  if (const char* j = std::getenv("VERA_TEST_JOBS")) threads = std::max(1, std::atoi(j));
  std::atomic<size_t> next{0};
  {
    std::vector<std::jthread> pool;
    for (unsigned t = 0; t < threads; ++t)
      pool.emplace_back([&] {
        for (size_t i; (i = next.fetch_add(1)) < sources.size();) sources[i].check();
      });
  }
  fs::remove_all(base);
  Counts all;
  for (const Source& s : sources) {
    std::cout << s.report;
    all += s.count;
  }
  std::cout << std::format(
      "exe, threads, events, lib, osdi, plain, core, turns, rounds vs --run: {} same, {} differ, {} known to differ "
      "(tests/exe_vs_run.known), {} only compile\n",
      all.same, all.differ, all.expected, all.skipped);
  return all.differ || all.stale ? 1 : 0;
}
