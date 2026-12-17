// vamsc-test: the one runner for every data-driven suite under tests/.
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
//   //@ stage: sema        -> --stop-after=sema
//   //@ dump: ast          -> --dump=ast
//   //@ args: -D FOO=1     extra compiler arguments
//   //@ check: run         build an executable, run it with `//@ run:`, compare its output (golden)
//   //@ run: en=1 : clk=1  arguments of the compiled program (digital: steps separated by `:`)
//   //@ eval: a=1.5 b=0    operating point for numeric / backend checks
//   //@ exit: 1            expected exit status (default: 1 iff an ERROR is annotated)
//   //@ revisions: a b     run once per revision; `//@[a] args: ...` and `//[a]~ ERROR ...`
//                          apply to revision `a` only
//
// Files ending in .inc are incremental-compilation scripts (see tests/incremental/).
//
//   vamsc-test [--root <project dir>] [--bless] [--filter <substring>] [--list]
//
// --bless rewrites the expectation files (.golden, .stderr) from the current output:
// review the resulting `git diff` like any other change.
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

#include "vams/driver/session.h"

namespace fs = std::filesystem;
using namespace vams;

namespace {

struct Config {
  std::string root = ".";
  std::string filter;
  bool bless = false, list = false;
};

struct Outcome {
  enum Kind { Pass, Fail, Skip } kind = Pass;
  std::string detail;
};
Outcome fail(std::string why) { return {Outcome::Fail, std::move(why)}; }

std::string readFile(const fs::path& p, bool* ok = nullptr) {
  std::ifstream in(p, std::ios::binary);
  if (ok) *ok = static_cast<bool>(in);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}
void writeFile(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }

std::vector<std::string> splitLines(const std::string& s) {
  std::vector<std::string> lines;
  std::istringstream in(s);
  for (std::string l; std::getline(in, l);) lines.push_back(l);
  return lines;
}
std::vector<std::string> splitWords(std::string_view s) {
  std::vector<std::string> words;
  std::istringstream in{std::string(s)};
  for (std::string w; in >> w;) words.push_back(w);
  return words;
}
std::string trim(std::string_view s) {
  size_t b = s.find_first_not_of(" \t\r"), e = s.find_last_not_of(" \t\r");
  return b == std::string_view::npos ? std::string() : std::string(s.substr(b, e - b + 1));
}

// A readable description of the first difference between two texts.
std::string diffText(const std::string& expected, const std::string& actual) {
  std::vector<std::string> e = splitLines(expected), a = splitLines(actual);
  size_t i = 0;
  while (i < e.size() && i < a.size() && e[i] == a[i]) ++i;
  std::string out = std::format("    first difference at line {}:\n", i + 1);
  for (size_t k = i; k < std::min(e.size(), i + 6); ++k) out += "    - " + e[k] + "\n";
  for (size_t k = i; k < std::min(a.size(), i + 6); ++k) out += "    + " + a[k] + "\n";
  return out;
}

// ---- the test description parsed from `//@` lines -------------------------------------------
struct Annotation {
  uint32_t line = 0;        // 0 = anywhere (`//~?`)
  bool error = false;       // ERROR or WARN
  std::string code, text, revision;
  bool matched = false;
};
struct TestSpec {
  std::string check, stage, dump, eval, run;
  std::vector<std::string> args, revisions;
  int exitCode = -1;
  std::vector<Annotation> annotations;
  struct Check {
    enum Kind { Plain, Next, Not } kind;
    std::string pattern;
  };
  std::vector<Check> checks;
  bool any = false;              // has `//@` directives at all
  bool anyAnnotation = false;    // has `//~` annotations in some revision
};

// Parses the directives that apply to `revision` ("" = no revisions).
TestSpec parseSpec(const std::string& source, const std::string& revision) {
  TestSpec t;
  std::vector<std::string> lines = splitLines(source);
  uint32_t lastAnnotated = 0;
  for (uint32_t ln = 0; ln < lines.size(); ++ln) {
    const std::string& line = lines[ln];
    // ---- //@ key: value   and   //@[rev] key: value
    if (size_t at = line.find("//@"); at != std::string::npos && trim(line.substr(0, at)).empty()) {
      std::string_view rest = std::string_view(line).substr(at + 3);
      std::string rev;
      if (!rest.empty() && rest[0] == '[') {
        size_t close = rest.find(']');
        rev = std::string(rest.substr(1, close - 1));
        rest = rest.substr(close + 1);
      }
      size_t colon = rest.find(':');
      if (colon == std::string_view::npos) continue;
      std::string key = trim(rest.substr(0, colon)), value = trim(rest.substr(colon + 1));
      t.any = true;
      if (key == "revisions") t.revisions = splitWords(value);
      if (!rev.empty() && rev != revision) continue;
      if (key == "check") t.check = value;
      else if (key == "stage") t.stage = value;
      else if (key == "dump") t.dump = value;
      else if (key == "eval") t.eval = value;
      else if (key == "run") t.run = value;
      else if (key == "exit") t.exitCode = std::atoi(value.c_str());
      else if (key == "args")
        for (std::string& w : splitWords(value)) t.args.push_back(std::move(w));
      continue;
    }
    // ---- //~ ERROR VA0302 text   //~^ ...   //~| ...   //~? ...   //[rev]~ ...
    {
      size_t at = line.find("//~"), p = at + 3;
      std::string annRev;
      if (at == std::string::npos) {   // revision form: //[rev]~
        at = line.find("//[");
        size_t close = at == std::string::npos ? at : line.find("]~", at);
        if (close != std::string::npos) {
          annRev = line.substr(at + 3, close - at - 3);
          p = close + 2;
        } else {
          at = std::string::npos;
        }
      }
      if (at != std::string::npos) {
        Annotation a;
        a.revision = annRev;
        uint32_t target = ln + 1;
        if (p < line.size() && line[p] == '?') {
          target = 0;
          ++p;
        } else if (p < line.size() && line[p] == '|') {
          target = lastAnnotated;
          ++p;
        } else {
          while (p < line.size() && line[p] == '^') {
            --target;
            ++p;
          }
        }
        std::vector<std::string> words = splitWords(std::string_view(line).substr(p));
        if (words.size() >= 2 && (words[0] == "ERROR" || words[0] == "WARN")) {
          a.line = target;
          a.error = words[0] == "ERROR";
          a.code = words[1];
          for (size_t w = 2; w < words.size(); ++w) a.text += (w > 2 ? " " : "") + words[w];
          lastAnnotated = target;
          t.anyAnnotation = true;
          if (a.revision.empty() || a.revision == revision) t.annotations.push_back(a);
        }
      }
    }
    // ---- // CHECK: ...
    for (auto [prefix, kind] : {std::pair{"// CHECK-NEXT:", TestSpec::Check::Next}, {"// CHECK-NOT:", TestSpec::Check::Not}, {"// CHECK:", TestSpec::Check::Plain}})
      if (size_t at = line.find(prefix); at != std::string::npos) {
        t.checks.push_back({kind, trim(line.substr(at + std::strlen(prefix)))});
        break;
      }
  }
  if (t.check.empty()) t.check = t.anyAnnotation ? "ui" : !t.checks.empty() ? "filecheck" : "golden";
  return t;
}

// ---- running the compiler ---------------------------------------------------------------------
std::expected<Options, std::string> optionsFor(const std::string& path, const TestSpec& t) {
  std::vector<std::string> args = {"-I", "stdlib", "--verify-each", "--color=never"};   // every test verifies the IR after each pass
  if (!t.stage.empty()) args.push_back("--stop-after=" + t.stage);
  if (!t.dump.empty()) args.push_back("--dump=" + t.dump);
  args.insert(args.end(), t.args.begin(), t.args.end());
  args.push_back(path);
  return parseArgs(args);
}

std::string collapseSpaces(const std::string& s) {
  std::string out;
  for (char c : trim(s)) {
    if ((c == ' ' || c == '\t') && !out.empty() && out.back() == ' ') continue;
    out += c == '\t' ? ' ' : c;
  }
  return out;
}

// Compares `actual` with the expectation file, or rewrites the file under --bless.
Outcome compareOrBless(const Config& cfg, const fs::path& expectedPath, const std::string& actual, std::set<std::string>& used, int& blessed) {
  used.insert(expectedPath.string());
  bool exists = false;
  std::string expected = readFile(expectedPath, &exists);
  if (exists && expected == actual) return {};
  if (cfg.bless) {
    writeFile(expectedPath, actual);
    ++blessed;
    return {};
  }
  if (!exists) return fail("    missing expectation file " + expectedPath.string() + " (run with --bless to create it)\n");
  return fail("    output differs from " + expectedPath.string() + "\n" + diffText(expected, actual) + "    (run with --bless to accept the new output)\n");
}

fs::path expectationPath(const fs::path& test, const std::string& revision, const std::string& kind) {
  fs::path p = test;
  p.replace_extension();
  return p.string() + (revision.empty() ? "" : "." + revision) + "." + kind;
}

Outcome runGolden(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev, std::set<std::string>& used, int& blessed) {
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  std::string out, err;
  int code = runCompiler(*options, out, err);
  int want = t.exitCode >= 0 ? t.exitCode : 0;
  std::string text = out;
  if (!err.empty()) text += "--- diagnostics ---\n" + err;
  if (code != want) return fail(std::format("    exit status {} (expected {})\n{}", code, want, err));
  return compareOrBless(cfg, expectationPath(path, rev, (t.dump.empty() ? std::string("out") : t.dump) + ".golden"), text, used, blessed);
}

// CHECK patterns are literal text, except that `[[#]]` stands for one or more digits
// (so tests do not hard-code instruction numbers).
bool matchesAt(std::string_view line, size_t pos, std::string_view pattern) {
  for (;;) {
    size_t hole = pattern.find("[[#]]");
    std::string_view literal = pattern.substr(0, hole);
    if (pos > line.size() || line.substr(pos, literal.size()) != literal) return false;
    pos += literal.size();
    if (hole == std::string_view::npos) return true;
    size_t digits = pos;
    while (digits < line.size() && line[digits] >= '0' && line[digits] <= '9') ++digits;
    if (digits == pos) return false;
    pos = digits;
    pattern = pattern.substr(hole + 5);
  }
}
bool lineContains(std::string_view line, std::string_view pattern) {
  for (size_t pos = 0; pos <= line.size(); ++pos)
    if (matchesAt(line, pos, pattern)) return true;
  return false;
}

Outcome runFileCheck(const fs::path& path, const TestSpec& t) {
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  std::string out, err;
  int code = runCompiler(*options, out, err);
  int want = t.exitCode >= 0 ? t.exitCode : 0;
  if (code != want) return fail(std::format("    exit status {} (expected {})\n{}", code, want, err));
  std::vector<std::string> lines = splitLines(out);
  for (std::string& l : lines) l = collapseSpaces(l);
  size_t pos = 0;   // index of the line after the last match
  std::vector<std::string> pendingNot;
  auto checkNots = [&](size_t from, size_t to) -> std::string {
    for (const std::string& n : pendingNot)
      for (size_t i = from; i < to; ++i)
        if (lineContains(lines[i], n)) return std::format("    CHECK-NOT: `{}` found on output line {}: {}\n", n, i + 1, lines[i]);
    pendingNot.clear();
    return {};
  };
  for (const TestSpec::Check& c : t.checks) {
    std::string pattern = collapseSpaces(c.pattern);
    if (c.kind == TestSpec::Check::Not) {
      pendingNot.push_back(pattern);
      continue;
    }
    size_t found = lines.size();
    if (c.kind == TestSpec::Check::Next) {
      if (pos < lines.size() && lineContains(lines[pos], pattern)) found = pos;
      else return fail(std::format("    CHECK-NEXT: `{}` is not on output line {}{}\n", pattern, pos + 1, pos < lines.size() ? ": " + lines[pos] : " (end of output)"));
    } else {
      for (size_t i = pos; i < lines.size() && found == lines.size(); ++i)
        if (lineContains(lines[i], pattern)) found = i;
      if (found == lines.size()) return fail(std::format("    CHECK: `{}` not found after output line {}\n--- output ---\n{}", pattern, pos, out));
    }
    if (std::string bad = checkNots(pos, found); !bad.empty()) return fail(bad);
    pos = found + 1;
  }
  if (std::string bad = checkNots(pos, lines.size()); !bad.empty()) return fail(bad);
  return {};
}

Outcome runUi(const Config& cfg, const fs::path& path, TestSpec t, const std::string& rev, std::set<std::string>& used, int& blessed) {
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  Compilation c(*options);
  runPipeline(c, nullptr);
  std::vector<Diagnostic> ds = c.diags.all();
  DiagContext ctx{c.sm, &c.tokens};
  sortDiagnostics(ds, ctx);

  // Precise and exhaustive: every diagnostic needs an annotation and vice versa.
  std::string problems;
  for (const Diagnostic& d : ds) {
    ResolvedSpan r = resolveSpan(d.primary.span, ctx);
    uint32_t line = r.valid && c.sm.fileOf(r.range.begin) == c.root ? c.sm.lineCol(r.range.begin).line : 0;
    bool isError = d.severity >= Severity::Error;
    std::string_view code = info(d.id).code;
    Annotation* hit = nullptr;
    for (Annotation& a : t.annotations)
      if (!a.matched && a.error == isError && a.code == code && (a.line == line || a.line == 0) && d.message.find(a.text) != std::string::npos) {
        hit = &a;
        if (a.line == line) break;   // prefer an exact line match over `//~?`
      }
    if (hit) hit->matched = true;
    else problems += std::format("    unexpected {} {} at line {}: {}\n", isError ? "ERROR" : "WARN", code, line, d.message);
  }
  for (const Annotation& a : t.annotations)
    if (!a.matched) problems += std::format("    expected {} {} at line {} was not reported{}\n", a.error ? "ERROR" : "WARN", a.code, a.line, a.text.empty() ? "" : " (with text `" + a.text + "`)");
  if (!problems.empty()) return fail(problems);

  std::string rendered;
  renderCompilationDiagnostics(c, RenderOptions{ErrorFormat::Human, false}, false, rendered);
  return compareOrBless(cfg, expectationPath(path, rev, "stderr"), rendered, used, blessed);
}

std::string evalPoint(const TestSpec& t) {
  std::string p;
  for (const std::string& w : splitWords(t.eval)) p += (p.empty() ? "" : ",") + w;
  return p;
}

Outcome runNumeric(const fs::path& path, const TestSpec& t) {
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  options->stopAfter = Stage::Opt;
  Compilation c(*options);
  runPipeline(c, nullptr);
  if (c.diags.hasErrors()) {
    std::string err;
    renderCompilationDiagnostics(c, RenderOptions{}, false, err);
    return fail("    does not compile:\n" + err);
  }
  bool any = false;
  for (const AmirModule& m : c.amir.modules) {
    if (contributionCount(m) == 0) continue;
    auto point = parseEvalPoint(m, c.strings, evalPoint(t));
    if (!point) continue;
    any = true;
    std::string report;
    if (!checkJacobian(m, *point, 1e-5, report)) return fail("    Jacobian mismatch in module `" + std::string(c.strings.str(m.name)) + "`:\n" + report);
  }
  return any ? Outcome{} : fail("    no module accepted the `//@ eval:` point\n");
}

// Golden test of a compiled program: build an executable with the real driver, run it
// with the `//@ run:` arguments and compare what it prints. It is run a second time with
// --batch, where the runtime drives many instances with varied inputs through the SIMD
// batch kernel and checks every one of them against the single-instance kernel.
Outcome runProgram(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev, std::set<std::string>& used, int& blessed) {
  static int linkerAvailable = -1;
  if (linkerAvailable < 0) linkerAvailable = std::system("cc --version > /dev/null 2>&1") == 0;
  if (!linkerAvailable) return {Outcome::Skip, "    no C compiler driver (`cc`) on PATH to link with\n"};
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
  fs::create_directories(dir);
  options->stopAfter = Stage::Emit;
  options->emit = EmitKind::Executable;
  options->output = (dir / "model").string();
  std::string out, err;
  if (runCompiler(*options, out, err) != 0) return fail("    cannot build the executable:\n" + err);
  std::string args;
  for (const std::string& w : splitWords(t.run)) args += " '" + w + "'";
  for (const char* mode : {"", " --batch 37"}) {
    std::string run = std::format("{0}/model{1}{2} > {0}/out{3}.txt 2> {0}/err.txt", dir.string(), mode, args, *mode ? "-batch" : "");
    if (std::system(run.c_str()) != 0) return fail(std::string("    the compiled program failed") + (*mode ? " in batch mode" : "") + ":\n" + readFile(dir / "err.txt"));
  }
  std::string text = readFile(dir / "out.txt");
  fs::remove_all(dir);
  return compareOrBless(cfg, expectationPath(path, rev, "run.golden"), text, used, blessed);
}

// Differential test of the LLVM back end: build an executable with the real driver,
// run it at the test point, and compare every output with the AMIR interpreter. The
// program is run twice: once through the scalar kernel, and once with --batch, where the
// runtime also checks every instance of the SIMD batch kernel against the scalar one.
Outcome runBackend(const fs::path& path, const TestSpec& t) {
  static int linkerAvailable = -1;
  if (linkerAvailable < 0) linkerAvailable = std::system("cc --version > /dev/null 2>&1") == 0;
  if (!linkerAvailable) return {Outcome::Skip, "    no C compiler driver (`cc`) on PATH to link with\n"};
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  options->stopAfter = Stage::Opt;
  Compilation c(*options);
  runPipeline(c, nullptr);
  if (c.diags.hasErrors()) return fail("    does not compile\n");
  bool any = false;
  for (const AmirModule& m : c.amir.modules) {
    if (contributionCount(m) == 0) continue;
    auto point = parseEvalPoint(m, c.strings, evalPoint(t));
    if (!point) continue;
    any = true;
    point->ddt.assign(m.numStates, 0.25);   // a non-zero ddt exercises the reactive path
    std::string name(c.strings.str(m.name));
    uint32_t nets = static_cast<uint32_t>(m.nets.size()), contribs = contributionCount(m);

    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
    fs::create_directories(dir);
    Options build = *options;
    build.stopAfter = Stage::Emit;
    build.emit = EmitKind::Executable;
    build.top = name;
    build.output = (dir / "model").string();
    std::string out, err;
    if (runCompiler(build, out, err) != 0) return fail("    cannot build the executable:\n" + err);
    std::string pointArgs = " --ddt 0.25";
    for (const std::string& w : splitWords(t.eval)) pointArgs += " '" + w + "'";

    std::vector<double> scalarOut, batchOut;
    for (int batch = 0; batch < 2; ++batch) {
      std::string run = std::format("{0}/model --raw{1}{2} > {0}/out.txt 2> {0}/err.txt", dir.string(), batch ? " --batch 37" : "", pointArgs);
      if (std::system(run.c_str()) != 0) return fail(std::string("    the compiled model failed") + (batch ? " in batch mode" : "") + ":\n" + readFile(dir / "err.txt"));
      for (const std::string& l : splitLines(readFile(dir / "out.txt"))) (batch ? batchOut : scalarOut).push_back(std::strtod(l.c_str(), nullptr));
    }
    fs::remove_all(dir);

    // The same numbers from the interpreter, in the C ABI's layout.
    EvalOutput ref;
    evaluate(m, *point, ref);
    std::map<uint32_t, uint32_t> ordinal;
    for (uint32_t i = 0, n = 0; i < m.body.insts.size(); ++i) {
      AOp op = static_cast<AOp>(m.body.insts[i].op);
      if (op == AOp::ContribFlow || op == AOp::ContribPotential) ordinal[i] = n++;
    }
    std::vector<double> want(contribs + 2 * contribs * nets, 0.0);
    for (const auto& k : ref.contributions) want[ordinal[k.inst]] += k.value;
    for (const auto& j : ref.jacobian) want[contribs + (j.reactive ? contribs * nets : 0) + ordinal[j.contribInst] * nets + j.net] += j.value;
    for (const std::vector<double>* got : {&scalarOut, &batchOut}) {
      const char* which = got == &scalarOut ? "scalar kernel" : "batch kernel";
      if (got->size() != want.size()) return fail(std::format("    the {} printed {} values, expected {}\n", which, got->size(), want.size()));
      for (size_t i = 0; i < want.size(); ++i)
        if (std::fabs((*got)[i] - want[i]) > 1e-9 * std::max({1.0, std::fabs((*got)[i]), std::fabs(want[i])}))
          return fail(std::format("    output {} differs: {} {:.12g}, interpreter {:.12g}\n", i, which, (*got)[i], want[i]));
    }
  }
  return any ? Outcome{} : fail("    no module accepted the `//@ eval:` point\n");
}

// ---- incremental scripts ------------------------------------------------------------------------
//   #@ args: -x verilog-a        compiler arguments (optional, before the first step)
//   === file main.va             sets the text of a file; the first file is the root
//   ...text...
//   === build                    builds, then checks the assertions that follow:
//   ran: tokens module_amir=1    these queries executed (optionally: exactly N times)
//   not-ran: module_amir         these queries did not execute at all
//   errors: 0                    number of errors reported
//   output: text                 the dump contains this text
Outcome runIncremental(const fs::path& path) {
  std::vector<std::string> lines = splitLines(readFile(path));
  std::vector<std::string> args = {"-I", "stdlib", "--verify-each"};
  size_t i = 0;
  for (const std::string& line : lines) {   // `#@ args:` may appear anywhere before the first step
    if (line.starts_with("===")) break;
    size_t colon = line.find(':');
    if (line.starts_with("#@") && colon != std::string::npos && trim(line.substr(2, colon - 2)) == "args")
      for (std::string& w : splitWords(line.substr(colon + 1))) args.push_back(std::move(w));
  }
  std::unique_ptr<IncrementalSession> session;
  std::string root;
  std::vector<std::pair<std::string, std::string>> pending;   // file edits not yet applied
  int step = 0;
  while (i < lines.size()) {
    std::string header = trim(lines[i++]);
    if (header.empty() || header[0] == '#') continue;
    if (header.starts_with("=== file ")) {
      std::string name = trim(header.substr(9)), text;
      for (; i < lines.size() && !lines[i].starts_with("==="); ++i) text += lines[i] + "\n";
      if (root.empty()) root = name;
      pending.emplace_back(name, text);
      continue;
    }
    if (header != "=== build") return fail("    unknown script line: " + header + "\n");
    ++step;
    if (!session) {
      std::vector<std::string> a = args;
      a.push_back(root);
      auto options = parseArgs(a);
      if (!options) return fail("    bad arguments: " + options.error() + "\n");
      options->hasSourceText = true;
      for (auto& [name, text] : pending)
        if (name == root) options->sourceText = text;
      session = std::make_unique<IncrementalSession>(*options);
    }
    for (auto& [name, text] : pending) session->setSource(name, text);
    pending.clear();
    BuildResult r = session->build(RenderOptions{});
    for (; i < lines.size() && !lines[i].starts_with("==="); ++i) {
      std::string line = trim(lines[i]);
      if (line.empty() || line[0] == '#') continue;
      size_t colon = line.find(':');
      std::string key = trim(line.substr(0, colon)), value = colon == std::string::npos ? "" : trim(line.substr(colon + 1));
      auto where = [&] { return std::format("    build {} (re-ran: {}): ", step, r.ranSummary()); };
      if (key == "errors") {
        if (r.errors != static_cast<uint32_t>(std::atoi(value.c_str()))) return fail(where() + std::format("{} error(s), expected {}\n{}", r.errors, value, r.diagnostics));
      } else if (key == "output") {
        if (r.output.find(value) == std::string::npos) return fail(where() + "output does not contain `" + value + "`\n" + r.output);
      } else if (key == "ran" || key == "not-ran") {
        for (const std::string& w : splitWords(value)) {
          size_t eq = w.find('=');
          std::string kind = w.substr(0, eq);
          auto it = std::ranges::find(kQueryNames, kind);
          if (it == std::end(kQueryNames)) return fail("    unknown query kind `" + kind + "`\n");
          uint32_t n = r.stats.executed[it - std::begin(kQueryNames)];
          if (key == "not-ran" && n != 0) return fail(where() + std::format("`{}` ran {} time(s), expected not to run\n", kind, n));
          if (key == "ran" && eq == std::string::npos && n == 0) return fail(where() + "`" + kind + "` did not run\n");
          if (key == "ran" && eq != std::string::npos && n != static_cast<uint32_t>(std::atoi(w.c_str() + eq + 1)))
            return fail(where() + std::format("`{}` ran {} time(s), expected {}\n", kind, n, w.substr(eq + 1)));
        }
      } else {
        return fail("    unknown assertion: " + line + "\n");
      }
    }
  }
  return step ? Outcome{} : fail("    script has no `=== build` step\n");
}

bool isTestSource(const fs::path& p) {
  std::string ext = p.extension().string();
  return ext == ".v" || ext == ".va" || ext == ".vams";
}

}  // namespace

int main(int argc, char** argv) {
  Config cfg;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--bless") cfg.bless = true;
    else if (a == "--list") cfg.list = true;
    else if (a == "--root" && i + 1 < argc) cfg.root = argv[++i];
    else if (a == "--filter" && i + 1 < argc) cfg.filter = argv[++i];
    else {
      std::cerr << "usage: vamsc-test [--root <project dir>] [--bless] [--filter <substring>] [--list]\n";
      return 2;
    }
  }
  // Run from the project root so that every path in every expectation file is relative.
  if (chdir(cfg.root.c_str()) != 0 || !fs::exists("tests")) {
    std::cerr << "vamsc-test: `" << cfg.root << "` is not the project root (no tests/ directory)\n";
    return 2;
  }

  std::vector<fs::path> tests;
  for (const auto& entry : fs::recursive_directory_iterator("tests")) {
    const fs::path& p = entry.path();
    std::string s = p.generic_string();
    // inputs/ holds include files, fuzz/ and bench/ have their own drivers.
    if (s.find("/inputs/") != std::string::npos || s.starts_with("tests/fuzz/") || s.starts_with("tests/bench/")) continue;
    if (entry.is_regular_file() && (isTestSource(p) || p.extension() == ".inc")) tests.push_back(p);
  }
  std::ranges::sort(tests);

  std::set<std::string> used;
  std::map<std::string, std::pair<int, int>> perSuite;   // suite -> (passed, failed)
  int passed = 0, failed = 0, skipped = 0, blessed = 0;
  for (const fs::path& path : tests) {
    std::string name = path.generic_string();
    if (!cfg.filter.empty() && name.find(cfg.filter) == std::string::npos) continue;
    if (cfg.list) {
      std::cout << name << "\n";
      continue;
    }
    std::string suite = fs::path(name).parent_path().generic_string();
    std::vector<std::pair<std::string, Outcome>> results;   // (revision, outcome)
    if (path.extension() == ".inc") {
      results.emplace_back("", runIncremental(path));
    } else {
      std::string source = readFile(path);
      TestSpec base = parseSpec(source, "");
      if (!base.any) results.emplace_back("", fail("    no `//@` directives: say how this test is checked (see tests/README.md)\n"));
      std::vector<std::string> revisions = base.revisions.empty() ? std::vector<std::string>{""} : base.revisions;
      for (const std::string& rev : revisions) {
        if (!base.any) break;
        TestSpec t = parseSpec(source, rev);
        Outcome o;
        if (t.check == "golden") o = runGolden(cfg, path, t, rev, used, blessed);
        else if (t.check == "ui") o = runUi(cfg, path, t, rev, used, blessed);
        else if (t.check == "filecheck") o = runFileCheck(path, t);
        else if (t.check == "numeric") o = runNumeric(path, t);
        else if (t.check == "backend") o = runBackend(path, t);
        else if (t.check == "run") o = runProgram(cfg, path, t, rev, used, blessed);
        else o = fail("    unknown `//@ check: " + t.check + "`\n");
        results.emplace_back(rev, o);
      }
    }
    for (const auto& [rev, o] : results) {
      std::string label = name + (rev.empty() ? "" : " [" + rev + "]");
      if (o.kind == Outcome::Pass) {
        ++passed;
        ++perSuite[suite].first;
      } else if (o.kind == Outcome::Skip) {
        ++skipped;
        std::cout << "skip  " << label << "\n" << o.detail;
      } else {
        ++failed;
        ++perSuite[suite].second;
        std::cout << "FAIL  " << label << "\n" << o.detail;
      }
    }
  }
  if (cfg.list) return 0;

  // Expectation files no test refers to are stale: a renamed or deleted test left them behind.
  if (cfg.filter.empty())
    for (const auto& entry : fs::recursive_directory_iterator("tests")) {
      std::string ext = entry.path().extension().string(), s = entry.path().generic_string();
      if ((ext != ".golden" && ext != ".stderr") || used.contains(entry.path().string())) continue;
      if (cfg.bless) {
        fs::remove(entry.path());
        ++blessed;
      } else {
        ++failed;
        std::cout << "FAIL  " << s << "\n    stale expectation file: no test produces it (delete it, or run --bless)\n";
      }
    }

  for (const auto& [suite, counts] : perSuite)
    std::cout << std::format("{:<22} {:>3} passed{}\n", suite, counts.first, counts.second ? std::format(", {} FAILED", counts.second) : "");
  std::cout << std::format("{} passed, {} failed, {} skipped", passed, failed, skipped);
  if (cfg.bless) std::cout << std::format(", {} expectation file(s) rewritten", blessed);
  std::cout << "\n";
  return failed ? 1 : 0;
}
