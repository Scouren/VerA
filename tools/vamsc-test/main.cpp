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
//   //@ check: osdi        an OSDI library built by the LLVM back end, loaded and driven by the
//                          OSDI host (tests/host/osdi_host.c), vs the AMIR interpreter (`//@ eval:`)
//                          and/or vs <stem>.osdi.golden (`//@ run:` = the host's arguments)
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
//   vamsc-test --kernel-vs-machine [compiler options] file
//                          the compiled point kernel of every analog module of the file against
//                          the reference interpreter, in process (see kernelVsMachine below)
//
// --bless rewrites the expectation files (.golden, .stderr) from the current output:
// review the resulting `git diff` like any other change.
#include <dlfcn.h>
#include <sys/wait.h>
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

#include "../../runtime/vams_model.h"
#include "vams/driver/session.h"
#include "vams/ir/amir_machine.h"
#include "vams/run/testbench.h"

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

// Are two results of the same computation the same number? NaN equals NaN and an
// infinity only itself; otherwise the difference is judged against `scale`, which is at
// least as large as either value (pass the sum of the magnitudes of the terms of a sum,
// so that cancellation is judged against what was cancelled).
bool sameValue(double got, double want, double scale, double tolerance = 1e-9) {
  if (std::isnan(got) || std::isnan(want)) return std::isnan(got) && std::isnan(want);
  if (std::isinf(got) || std::isinf(want)) return got == want;
  return std::fabs(got - want) <= tolerance * std::max({scale, std::fabs(got), std::fabs(want)});
}

int exitStatus(int waitStatus) { return WIFEXITED(waitStatus) ? WEXITSTATUS(waitStatus) : -1; }

// ---- the node form, from the interpreter ------------------------------------------------------
// What eval_nodes (and an OSDI library) must produce at a point, derived from the
// interpreter's per-contribution results: a contribution I(p, n) <+ v adds +v to node p
// and -v to node n. The resistive part is the value with every ddt() at zero. The
// charge behind a ddt() site is the value of its operand, times the factor with which
// the contribution depends on that ddt(): measured by evaluating once more with that
// ddt() at a large power of two (so that the difference quotient is exact to rounding).
struct NodeReference {
  struct Sum {
    double value = 0.0, scale = 0.0;   // scale: the sum of the terms' magnitudes
    void add(double v) {
      value += v;
      scale += std::fabs(v);
    }
  };
  std::vector<Sum> current, charge;                          // per net
  std::map<std::pair<uint32_t, uint32_t>, Sum> resist, react;   // (row, column) -> dI/dV, dQ/dV
};

NodeReference nodeReference(const AmirModule& m, EvalInput point) {
  NodeReference ref;
  ref.current.resize(m.nets.size());
  ref.charge.resize(m.nets.size());
  point.ddt.assign(m.numStates, 0.0);
  EvalOutput base;
  evaluate(m, point, base);
  auto stamp = [](std::vector<NodeReference::Sum>& into, uint32_t pos, uint32_t neg, double v) {
    if (pos != kNone32) into[pos].add(v);
    if (neg != kNone32) into[neg].add(-v);
  };
  for (const auto& c : base.contributions)
    if (c.flow) stamp(ref.current, c.pos, c.neg, c.value);
  for (const auto& j : base.jacobian) {
    const ir::Inst& contrib = m.body.insts[j.contribInst];
    if (static_cast<AOp>(contrib.op) != AOp::ContribFlow) continue;
    auto& into = j.reactive ? ref.react : ref.resist;
    if (contrib.a != kNone32) into[{contrib.a, j.net}].add(j.value);
    if (contrib.b != kNone32) into[{contrib.b, j.net}].add(-j.value);
  }
  const double big = 1099511627776.0;   // 2^40
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& inst = m.body.insts[i];
    if (static_cast<AOp>(inst.op) != AOp::Ddt || !base.executed[i]) continue;
    EvalInput probe = point;
    probe.ddt[inst.b] = big;
    EvalOutput with;
    evaluate(m, probe, with);
    double q = base.values[inst.a];
    for (const auto& c : base.contributions)
      for (const auto& w : with.contributions)
        if (w.inst == c.inst && c.flow && w.value != c.value) stamp(ref.charge, c.pos, c.neg, (w.value - c.value) / big * q);
  }
  return ref;
}

// Compares `R node v`, `Q node v`, `JR row col v`, `JQ row col v` lines (the --raw output
// of `model --nodes` and of the OSDI host) with the reference, scaled by `mfactor`.
// Every node must be reported, every reported Jacobian element must agree, and no
// element that is non-zero in the reference may be missing from the pattern.
std::string compareNodeForm(const NodeReference& ref, const std::string& text, double mfactor, const std::string& which) {
  std::vector<double> current(ref.current.size(), 0.0), charge(ref.charge.size(), 0.0);
  std::vector<uint8_t> seenCurrent(ref.current.size(), 0), seenCharge(ref.charge.size(), 0);
  std::map<std::pair<uint32_t, uint32_t>, double> resist, react;
  for (const std::string& line : splitLines(text)) {
    std::vector<std::string> w = splitWords(line);
    if (w.empty()) continue;
    auto number = [&](size_t i) { return std::strtod(w[i].c_str(), nullptr); };
    auto index = [&](size_t i) { return static_cast<uint32_t>(std::strtoul(w[i].c_str(), nullptr, 10)); };
    if ((w[0] == "R" || w[0] == "Q") && w.size() == 3 && index(1) < current.size()) {
      (w[0] == "R" ? current : charge)[index(1)] = number(2);
      (w[0] == "R" ? seenCurrent : seenCharge)[index(1)] = 1;
    } else if ((w[0] == "JR" || w[0] == "JQ") && w.size() == 4) {
      (w[0] == "JR" ? resist : react)[{index(1), index(2)}] = number(3);
    } else {
      return std::format("    {}: unexpected output line `{}`\n", which, line);
    }
  }
  for (uint32_t i = 0; i < current.size(); ++i) {
    if (!seenCurrent[i] || !seenCharge[i]) return std::format("    {}: node {} is not reported\n", which, i);
    if (!sameValue(current[i], ref.current[i].value * mfactor, ref.current[i].scale * std::fabs(mfactor)))
      return std::format("    {}: current into node {} is {:.12g}, interpreter {:.12g}\n", which, i, current[i], ref.current[i].value * mfactor);
    if (!sameValue(charge[i], ref.charge[i].value * mfactor, ref.charge[i].scale * std::fabs(mfactor)))
      return std::format("    {}: charge of node {} is {:.12g}, interpreter {:.12g}\n", which, i, charge[i], ref.charge[i].value * mfactor);
  }
  for (int reactive = 0; reactive < 2; ++reactive) {
    const auto& got = reactive ? react : resist;
    const auto& want = reactive ? ref.react : ref.resist;
    const char* what = reactive ? "dQ/dV" : "dI/dV";
    for (const auto& [at, value] : got) {
      auto it = want.find(at);
      double expected = it == want.end() ? 0.0 : it->second.value * mfactor, scale = it == want.end() ? 0.0 : it->second.scale * std::fabs(mfactor);
      if (!sameValue(value, expected, scale)) return std::format("    {}: {} at ({}, {}) is {:.12g}, interpreter {:.12g}\n", which, what, at.first, at.second, value, expected);
    }
    for (const auto& [at, sum] : want)
      if (sum.value != 0.0 && !got.contains(at))
        return std::format("    {}: {} at ({}, {}) is {:.12g} in the interpreter and missing from the Jacobian pattern\n", which, what, at.first, at.second, sum.value * mfactor);
  }
  return {};
}

// ---- the compiled point kernel against the reference interpreter -------------------------------
// The module is built into a shared library with the real driver, loaded with dlopen, and
// its eval_point is called next to AmirMachine::eval at the same sequence of points, both
// starting from a reset instance:
//   a static point; accepted
//   a transient step, evaluated at two different iterates; the second accepted
//   a second, longer transient step; accepted
//   a static point again
// The points are the test's (or the testbench's) operating point, perturbed by a fixed
// pseudo-random sequence. Every element of the residual and of the Jacobian must be the
// same double in both (bit for bit, or NaN in both): the kernel is written to mirror the
// interpreter operation for operation, so a difference of one unit in the last place is
// already a finding.
struct MachineComparison {
  uint32_t modules = 0, points = 0;
  uint64_t values = 0;
  std::vector<std::string> gaps;       // "<module>: <what the point kernel cannot compile>"
  std::string failure;                 // the first difference
};

bool sameBits(double a, double b) { return (std::isnan(a) && std::isnan(b)) || std::memcmp(&a, &b, sizeof a) == 0; }

// `eval` and `pointText`: the test's operating point ("a=1 b=0 r=2k"), may be empty.
// `libraryDir` must exist; the library is written there.
MachineComparison kernelVsMachine(Options options, const std::string& evalText, const fs::path& libraryDir) {
  MachineComparison out;
  Options front = options;
  front.stopAfter = Stage::Opt;
  front.emit = EmitKind::None;
  front.dump.clear();
  Compilation c(front);
  runPipeline(c, nullptr);
  if (c.diags.hasErrors()) {
    out.failure = "does not compile\n";
    return out;
  }
  // The testbench of the file, if it has one: its biases and parameters are a better
  // operating point than zeros.
  Testbench tb;
  if (c.root.valid())
    if (auto parsed = parseTestbench(c.sm.text(c.root))) tb = std::move(*parsed);

  std::vector<size_t> models;
  for (size_t i = 0; i < c.amir.modules.size(); ++i) {
    const AmirModule& m = c.amir.modules[i];
    if (contributionCount(m) == 0) continue;
    if (std::string gap = pointKernelGap(m, options.codegen.skipSysTasks); !gap.empty()) {
      out.gaps.push_back(std::string(c.strings.str(m.name)) + ": " + gap);
      continue;
    }
    models.push_back(i);
  }
  if (models.empty()) return out;

  fs::path lib = libraryDir / "kernel.so";
  Options build = options;
  build.stopAfter = Stage::Emit;
  build.emit = EmitKind::SharedLib;
  build.dump.clear();
  build.output = lib.string();
  build.codegen.pointKernel = true;
  std::string text, err;
  if (runCompiler(build, text, err) != 0) {
    // A module the planned kernels refuse for a reason of their own stops the whole library.
    out.failure = "cannot build the library:\n" + err;
    return out;
  }
  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    out.failure = std::string("cannot load the library: ") + dlerror() + "\n";
    return out;
  }
  for (size_t index : models) {
    const AmirModule& m = c.amir.modules[index];
    std::string name(c.strings.str(m.name));
    const vams_model* model = static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + name).c_str()));
    if (!model || !model->eval_point || !model->point_layout) {
      out.failure = "module `" + name + "`: the library has no eval_point (" + (model && model->point_form_missing ? model->point_form_missing : "no descriptor") + ")\n";
      break;
    }
    const size_t U = m.nets.size() + m.flows.size();
    if (model->abi_version != VAMS_ABI_VERSION || model->num_unknowns != U || model->num_flows != m.flows.size()) {
      out.failure = "module `" + name + "`: the descriptor disagrees with the module (ABI version or unknown count)\n";
      break;
    }
    // The operating point: the test's `//@ eval:` words if this module accepts them, else
    // the testbench's first values, else zeros.
    std::vector<double> x0(U, 0.0), params = m.paramDefaults;
    double temperature = tb.temperature;
    if (auto point = parseEvalPoint(m, c.strings, evalText); point && !evalText.empty()) {
      for (size_t i = 0; i < m.nets.size(); ++i) x0[i] = point->netPotentials[i];
      params = point->params;
      temperature = point->temperature;
    } else {
      auto bind = [&](const TbBinding& b) {
        if (b.values.empty() || b.unknown.kind != TbUnknown::Potential) return;
        for (size_t i = 0; i < m.nets.size(); ++i)
          if (c.strings.str(m.nets[i]) == b.unknown.a) x0[i] = b.values[0];
      };
      for (const TbBinding& b : tb.biases) bind(b);
      for (const TbBinding& b : tb.sweeps) bind(b);
      for (const TbBinding& b : tb.waves) bind(b);
      for (const TbParam& p : tb.params)
        for (size_t i = 0; i < m.params.size(); ++i)
          if (c.strings.str(m.params[i]) == p.name && !p.values.empty()) params[i] = p.values[0];
    }
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    auto perturbed = [&](double scale) {
      std::vector<double> x = x0;
      for (size_t i = 0; i < U; ++i) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        double unit = static_cast<double>(static_cast<int64_t>(seed >> 11) % 2001 - 1000) / 1000.0;   // -1 .. 1
        x[i] += scale * unit * (i < m.nets.size() ? 0.05 * (1.0 + std::fabs(x0[i])) : 1e-4);
      }
      return x;
    };
    struct Step {
      double abstime, dt, scale;
      bool accept;
    };
    const Step steps[] = {{0.0, 0.0, 0.0, true}, {1e-3, 1e-3, 1.0, false}, {1e-3, 1e-3, 0.5, true}, {2.5e-3, 1.5e-3, 1.0, true}, {2.5e-3, 0.0, 0.25, false}};

    AmirMachine machine(m, c.strings);
    machine.params = params;
    std::vector<double> state(model->point_layout->size + 1, 0.0), residual(U), jacobian(U * U);
    vams_point_reset(model, state.data());
    ++out.modules;
    for (size_t s = 0; s < std::size(steps) && out.failure.empty(); ++s) {
      const Step& step = steps[s];
      std::vector<double> x = perturbed(step.scale);
      MachinePoint p;
      p.x = x;
      p.temperature = temperature;
      p.abstime = step.abstime;
      p.dt = step.dt;
      p.analysis = step.dt > 0.0 ? AnalysisKind::Tran : AnalysisKind::Dc;
      MachineResult r;
      machine.eval(p, r);
      std::fill(residual.begin(), residual.end(), 7.0);
      std::fill(jacobian.begin(), jacobian.end(), 7.0);
      uint32_t status = vams_point_eval(model, x.data(), params.data(), temperature, step.abstime, step.dt, 0, state.data(), residual.data(), jacobian.data());
      auto where = [&] { return std::format("    module `{}`, point {} (t = {}, dt = {}): ", name, s, step.abstime, step.dt); };
      if ((status & VAMS_POINT_INDEX) != 0 || !r.failure.empty()) {
        if (((status & VAMS_POINT_INDEX) != 0) != !r.failure.empty())
          out.failure = where() + std::format("status {} from the kernel, the interpreter says `{}`\n", status, r.failure);
        break;   // both stopped at an index outside its array: nothing more to compare
      }
      for (size_t i = 0; i < U && out.failure.empty(); ++i)
        if (!sameBits(residual[i], r.residual[i]))
          out.failure = where() + std::format("residual[{}] is {:a} ({}), the interpreter has {:a} ({})\n", i, residual[i], residual[i], r.residual[i], r.residual[i]);
      for (size_t i = 0; i < U * U && out.failure.empty(); ++i)
        if (!sameBits(jacobian[i], r.jacobian[i]))
          out.failure = where() + std::format("jacobian[{}][{}] is {:a} ({}), the interpreter has {:a} ({})\n", i / U, i % U, jacobian[i], jacobian[i], r.jacobian[i], r.jacobian[i]);
      out.values += U + U * U;
      ++out.points;
      if (step.accept) {
        machine.accept();
        vams_point_accept(model, state.data());
      }
    }
    if (!out.failure.empty()) break;
  }
  dlclose(handle);
  return out;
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
  bool any = false, pointOnly = false;
  for (const AmirModule& m : c.amir.modules) {
    if (contributionCount(m) == 0) continue;
    auto point = parseEvalPoint(m, c.strings, evalPoint(t));
    if (!point) continue;
    if (!amirKernelGap(m).empty()) {   // branch flows, memory variables, ...: only the point kernel compiles this module (compared below)
      pointOnly = true;
      continue;
    }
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
    build.codegen.branchForm = true;   // this test also compares the per-contribution kernels with the interpreter's trace
    std::string out, err;
    if (runCompiler(build, out, err) != 0) return fail("    cannot build the executable:\n" + err);
    std::string pointArgs = " --branch --ddt 0.25";
    for (const std::string& w : splitWords(t.eval)) pointArgs += " '" + w + "'";

    std::vector<double> scalarOut, batchOut;
    for (int batch = 0; batch < 2; ++batch) {
      std::string run = std::format("{0}/model --raw{1}{2} > {0}/out.txt 2> {0}/err.txt", dir.string(), batch ? " --batch 37" : "", pointArgs);
      if (std::system(run.c_str()) != 0) return fail(std::string("    the compiled model failed") + (batch ? " in batch mode" : "") + ":\n" + readFile(dir / "err.txt"));
      for (const std::string& l : splitLines(readFile(dir / "out.txt"))) (batch ? batchOut : scalarOut).push_back(std::strtod(l.c_str(), nullptr));
    }
    std::string nodesPoint;
    for (const std::string& w : splitWords(t.eval)) nodesPoint += " '" + w + "'";
    auto nodesRun = [&](bool batch) {   // scalar: eval_nodes; batch: eval_nodes_batch, instance 0
      return std::format("{0}/model --raw --nodes{1}{2} > {0}/nodes{3}.txt 2> {0}/err.txt", dir.string(), batch ? " --batch 37" : "", nodesPoint, batch ? "-batch" : "");
    };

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
        if (!sameValue((*got)[i], want[i], 1.0))
          return fail(std::format("    output {} differs: {} {:.12g}, interpreter {:.12g}\n", i, which, (*got)[i], want[i]));
    }
    // The node form of the same executable (eval_nodes, and eval_nodes_resist against
    // it inside the program), when the model has one; otherwise the program must say so.
    auto target = resolveTarget(build.codegen);
    if (!target) return fail("    " + target.error() + "\n");
    KernelPlan plan = prepareKernel(m, build.codegen, *target);
    for (bool batch : {false, true}) {
      int status = exitStatus(std::system(nodesRun(batch).c_str()));
      if (!plan.nodes.ok) {
        if (status != 4) return fail(std::format("    the model has no node form ({}), but `--nodes` exited with status {} instead of 4\n", plan.nodes.why, status));
        continue;
      }
      if (status != 0) return fail(std::format("    `--nodes{}` failed with status {}:\n{}", batch ? " --batch" : "", status, readFile(dir / "err.txt")));
      std::string bad = compareNodeForm(nodeReference(m, *point), readFile(dir / (batch ? "nodes-batch.txt" : "nodes.txt")), 1.0, batch ? "node form, batch kernel" : "node form");
      if (!bad.empty()) return fail(bad);
    }
    fs::remove_all(dir);
  }
  // The point kernel of every module of the file against the reference interpreter, bit for bit.
  {
    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
    fs::create_directories(dir);
    MachineComparison cmp = kernelVsMachine(*options, t.eval, dir);
    fs::remove_all(dir);
    if (!cmp.failure.empty()) return fail("    point kernel against the interpreter:\n" + cmp.failure);
    for (const std::string& gap : cmp.gaps) return fail("    the point kernel cannot compile " + gap + "\n");
    if (cmp.modules == 0) return fail("    no module was compared with the interpreter\n");
    any = any || pointOnly;
  }
  return any ? Outcome{} : fail("    no module accepted the `//@ eval:` point\n");
}

// OSDI: the real driver builds `<name>.osdi`, and the OSDI host (tests/host/osdi_host.c)
// loads it with dlopen and drives it through the OSDI interface alone, as a simulator
// would. Two checks, either or both:
//   //@ eval: a=0.6 c=0 is=2e-14 inst.$mfactor=2
//       node voltages, model parameters, `inst.` instance parameters. The residuals,
//       charges and Jacobian the host loads are compared with the AMIR interpreter; the
//       host also checks the rest of the interface against itself (its exit status).
//   //@ run: --describe          with //@ exit: N
//       the host's arguments for a golden run: stdout must equal <stem>.osdi.golden.
Outcome runOsdi(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev, std::set<std::string>& used, int& blessed) {
  static int linkerAvailable = -1;
  if (linkerAvailable < 0) linkerAvailable = std::system("cc --version > /dev/null 2>&1") == 0;
  if (!linkerAvailable) return {Outcome::Skip, "    no C compiler driver (`cc`) on PATH to link with\n"};
  std::string host;
  if (const char* env = std::getenv("VAMSC_OSDI_HOST")) host = env;
#ifdef VAMS_OSDI_HOST
  if (host.empty()) host = VAMS_OSDI_HOST;
#endif
  if (host.empty() || !fs::exists(host)) return fail("    cannot find the OSDI host `" + host + "` (built from tests/host/osdi_host.c; set $VAMSC_OSDI_HOST)\n");
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
  fs::create_directories(dir);
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(dir, ignored);
    }
  } cleanup{dir};
  Options build = *options;
  build.stopAfter = Stage::Emit;
  build.emit = EmitKind::Osdi;
  build.output = (dir / "model.osdi").string();
  std::string out, err;
  if (runCompiler(build, out, err) != 0) return fail("    cannot build the OSDI library:\n" + err);

  if (!t.eval.empty()) {
    options->stopAfter = Stage::Opt;
    Compilation c(*options);
    runPipeline(c, nullptr);
    if (c.diags.hasErrors()) return fail("    does not compile\n");
    // `inst.` words are instance parameters: they override the model's value, and
    // inst.$mfactor multiplies everything the device adds to the circuit.
    std::string modelPoint, hostArgs;
    std::vector<std::pair<std::string, double>> instance;
    double mfactor = 1.0;
    for (const std::string& w : splitWords(t.eval)) {
      hostArgs += " '" + w + "'";
      size_t eq = w.find('=');
      if (!w.starts_with("inst.") || eq == std::string::npos) {
        modelPoint += (modelPoint.empty() ? "" : ",") + w;
        continue;
      }
      double value = std::strtod(w.c_str() + eq + 1, nullptr);
      if (w.substr(5, eq - 5) == "$mfactor") mfactor = value;
      else instance.emplace_back(w.substr(5, eq - 5), value);
    }
    bool any = false;
    for (const AmirModule& m : c.amir.modules) {
      if (contributionCount(m) == 0) continue;
      auto point = parseEvalPoint(m, c.strings, modelPoint);
      if (!point) continue;
      any = true;
      for (const auto& [name, value] : instance) {
        bool found = false;
        for (size_t i = 0; i < m.params.size(); ++i)
          if (c.strings.str(m.params[i]) == name) point->params[i] = value, found = true;
        if (!found) return fail("    `inst." + name + "` is not a parameter of module `" + std::string(c.strings.str(m.name)) + "`\n");
      }
      std::string run = std::format("'{0}' '{1}/model.osdi' --raw --device '{2}'{3} > '{1}/out.txt' 2> '{1}/err.txt'", host, dir.string(), c.strings.str(m.name), hostArgs);
      if (int status = exitStatus(std::system(run.c_str())); status != 0)
        return fail(std::format("    the OSDI host failed with status {}:\n{}", status, readFile(dir / "err.txt")));
      if (std::string bad = compareNodeForm(nodeReference(m, *point), readFile(dir / "out.txt"), mfactor, "OSDI library"); !bad.empty()) return fail(bad);
    }
    if (!any) return fail("    no module accepted the `//@ eval:` point\n");
  }
  if (!t.run.empty()) {
    std::string args;
    for (const std::string& w : splitWords(t.run)) args += " '" + w + "'";
    std::string run = std::format("'{0}' '{1}/model.osdi'{2} > '{1}/out.txt' 2> '{1}/err.txt'", host, dir.string(), args);
    int status = exitStatus(std::system(run.c_str())), want = t.exitCode >= 0 ? t.exitCode : 0;
    if (status != want) return fail(std::format("    the OSDI host exited with status {} (expected {}):\n{}{}", status, want, readFile(dir / "out.txt"), readFile(dir / "err.txt")));
    return compareOrBless(cfg, expectationPath(path, rev, "osdi.golden"), readFile(dir / "out.txt"), used, blessed);
  }
  return t.eval.empty() ? fail("    a `check: osdi` test needs `//@ eval:` or `//@ run:`\n") : Outcome{};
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

// `vamsc-test --kernel-vs-machine [compiler options] file`: one line per analog module.
//   same <module>: P points, V values        gap <module>: <what cannot be compiled yet>
//   DIFF ...                                  none: the file has no module with contributions
// Exit status: 0 nothing differs, 1 a difference or an error, 3 nothing could be compared.
int kernelVsMachineMain(std::vector<std::string> args) {
  args.insert(args.begin(), {"--verify-each", "--color=never"});
  auto options = parseArgs(args);
  if (!options) {
    std::cerr << "vamsc-test: " << options.error() << "\n";
    return 2;
  }
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-kvm-{}", getpid());
  fs::create_directories(dir);
  MachineComparison cmp = kernelVsMachine(*options, "", dir);
  fs::remove_all(dir);
  for (const std::string& gap : cmp.gaps) std::cout << "gap " << gap << "\n";
  if (!cmp.failure.empty()) {
    std::cout << "DIFF " << cmp.failure;
    return 1;
  }
  if (cmp.modules == 0) {
    if (cmp.gaps.empty()) std::cout << "none\n";
    return 3;
  }
  std::cout << std::format("same {} module(s): {} points, {} values\n", cmp.modules, cmp.points, cmp.values);
  return 0;
}

int main(int argc, char** argv) {
  Config cfg;
  if (argc > 1 && std::string(argv[1]) == "--kernel-vs-machine") return kernelVsMachineMain(std::vector<std::string>(argv + 2, argv + argc));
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
        else if (t.check == "osdi") o = runOsdi(cfg, path, t, rev, used, blessed);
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
