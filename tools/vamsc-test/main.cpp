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
//   //@ stdin: file        the standard input, a path from the project root (golden runs, --exe-vs-run)
//   //@ exit: 1            expected exit status (default: 1 iff an ERROR is annotated)
//   //@ revisions: a b     run once per revision; `//@[a] args: ...` and `//[a]~ ERROR ...`
//                          apply to revision `a` only
//
// Files ending in .inc are incremental-compilation scripts (see tests/incremental/).
//
//   vamsc-test [--root <project dir>] [--bless] [--filter <substring>] [--list]
//   vamsc-test --kernel-vs-machine [compiler options] file
//                          eval_point and eval_nodes of every analog module of the file against
//                          the reference interpreter, in process (see kernelVsMachine below)
//   vamsc-test --exe-vs-run [--root <project dir>] [--filter <substring>]
//                          every source of tests/{run,backend,mixed,vpi} that runs (Verilog, or
//                          a `//!` testbench) through `vamsc --run` and through `vamsc --emit=exe`
//                          and its program: standard output, standard error and exit status must
//                          be the same (see exeVsRunMain below)
//
// --bless rewrites the expectation files (.golden, .stderr) from the current output:
// review the resulting `git diff` like any other change.
#include <thread>
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>

#include "../../runtime/vams_model.h"
#include "../../runtime/vams_sim.h"
#include "vams/run/digital_run.h"
#include "vams/driver/session.h"
#include "vams/ir/amir_machine.h"
#include "vams/sim/testbench.h"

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
Outcome fail(std::string why) {
  return {Outcome::Fail, std::move(why)};
}

std::string readFile(const fs::path& p, bool* ok = nullptr) {
  std::ifstream in(p, std::ios::binary);
  if (ok) *ok = static_cast<bool>(in);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}
void writeFile(const fs::path& p, const std::string& text) {
  std::ofstream(p, std::ios::binary) << text;
}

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
      if (key == "check")
        t.check = value;
      else if (key == "stage")
        t.stage = value;
      else if (key == "dump")
        t.dump = value;
      else if (key == "eval")
        t.eval = value;
      else if (key == "run")
        t.run = value;
      else if (key == "stdin")
        t.input = value;
      else if (key == "exit")
        t.exitCode = std::atoi(value.c_str());
      else if (key == "args")
        for (std::string& w : splitWords(value)) t.args.push_back(std::move(w));
      continue;
    }
    // ---- //~ ERROR VA0302 text   //~^ ...   //~| ...   //~? ...   //[rev]~ ...
    {
      size_t at = line.find("//~"), p = at + 3;
      std::string annRev;
      if (at == std::string::npos) {  // revision form: //[rev]~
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
    for (auto [prefix, kind] : {std::pair{"// CHECK-NEXT:", TestSpec::Check::Next},
                                {"// CHECK-NOT:", TestSpec::Check::Not},
                                {"// CHECK:", TestSpec::Check::Plain}})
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
  std::vector<std::string> args = {"-I", "stdlib", "--verify-each",
                                   "--color=never"};  // every test verifies the IR after each pass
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
Outcome compareOrBless(const Config& cfg, const fs::path& expectedPath, const std::string& actual,
                       std::set<std::string>& used, int& blessed) {
  used.insert(expectedPath.string());
  bool exists = false;
  std::string expected = readFile(expectedPath, &exists);
  if (exists && expected == actual) return {};
  if (cfg.bless) {
    writeFile(expectedPath, actual);
    ++blessed;
    return {};
  }
  if (!exists)
    return fail("    missing expectation file " + expectedPath.string() + " (run with --bless to create it)\n");
  return fail("    output differs from " + expectedPath.string() + "\n" + diffText(expected, actual) +
              "    (run with --bless to accept the new output)\n");
}

fs::path expectationPath(const fs::path& test, const std::string& revision, const std::string& kind) {
  fs::path p = test;
  p.replace_extension();
  return p.string() + (revision.empty() ? "" : "." + revision) + "." + kind;
}

Outcome runGolden(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                  std::set<std::string>& used, int& blessed) {
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  std::string out, err;
  int code = runCompiler(*options, out, err);
  int want = t.exitCode >= 0 ? t.exitCode : 0;
  std::string text = out;
  if (!err.empty()) text += "--- diagnostics ---\n" + err;
  if (code != want) return fail(std::format("    exit status {} (expected {})\n{}", code, want, err));
  return compareOrBless(cfg, expectationPath(path, rev, (t.dump.empty() ? std::string("out") : t.dump) + ".golden"),
                        text, used, blessed);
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
  size_t pos = 0;  // index of the line after the last match
  std::vector<std::string> pendingNot;
  auto checkNots = [&](size_t from, size_t to) -> std::string {
    for (const std::string& n : pendingNot)
      for (size_t i = from; i < to; ++i)
        if (lineContains(lines[i], n))
          return std::format("    CHECK-NOT: `{}` found on output line {}: {}\n", n, i + 1, lines[i]);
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
      if (pos < lines.size() && lineContains(lines[pos], pattern))
        found = pos;
      else
        return fail(std::format("    CHECK-NEXT: `{}` is not on output line {}{}\n", pattern, pos + 1,
                                pos < lines.size() ? ": " + lines[pos] : " (end of output)"));
    } else {
      for (size_t i = pos; i < lines.size() && found == lines.size(); ++i)
        if (lineContains(lines[i], pattern)) found = i;
      if (found == lines.size())
        return fail(
            std::format("    CHECK: `{}` not found after output line {}\n--- output ---\n{}", pattern, pos, out));
    }
    if (std::string bad = checkNots(pos, found); !bad.empty()) return fail(bad);
    pos = found + 1;
  }
  if (std::string bad = checkNots(pos, lines.size()); !bad.empty()) return fail(bad);
  return {};
}

Outcome runUi(const Config& cfg, const fs::path& path, TestSpec t, const std::string& rev, std::set<std::string>& used,
              int& blessed) {
  auto options = optionsFor(path.string(), t);
  if (!options) return fail("    bad arguments: " + options.error() + "\n");
  // `--run` of a Verilog design: the digital simulator elaborates the syntax tree itself
  // (src/run/digital_run.cpp), so its compile-time diagnostics are what the test annotates.
  bool digital = options->run && languageFor(*options, path.string()) == Language::Verilog;
  if (digital) options->stopAfter = Stage::Parse, options->stopAfterSet = true;
  Compilation c(*options);
  runPipeline(c, nullptr);
  if (digital && !c.diags.hasErrors()) elaborateDigital(c);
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
      if (!a.matched && a.error == isError && a.code == code && (a.line == line || a.line == 0) &&
          d.message.find(a.text) != std::string::npos) {
        hit = &a;
        if (a.line == line) break;  // prefer an exact line match over `//~?`
      }
    if (hit)
      hit->matched = true;
    else
      problems +=
          std::format("    unexpected {} {} at line {}: {}\n", isError ? "ERROR" : "WARN", code, line, d.message);
  }
  for (const Annotation& a : t.annotations)
    if (!a.matched)
      problems += std::format("    expected {} {} at line {} was not reported{}\n", a.error ? "ERROR" : "WARN", a.code,
                              a.line, a.text.empty() ? "" : " (with text `" + a.text + "`)");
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
    if (!checkJacobian(m, *point, 1e-5, report))
      return fail("    Jacobian mismatch in module `" + std::string(c.strings.str(m.name)) + "`:\n" + report);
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

int exitStatus(int waitStatus) {
  return WIFEXITED(waitStatus) ? WEXITSTATUS(waitStatus) : -1;
}

// ---- the node form, from the interpreter ------------------------------------------------------
// What eval_nodes (and an OSDI library) must produce at a point, derived from the
// interpreter's per-contribution results: a contribution I(p, n) <+ v adds +v to node p
// and -v to node n. The resistive part is the value with every ddt() at zero. The
// charge behind a ddt() site is the value of its operand, times the factor with which
// the contribution depends on that ddt(): measured by evaluating once more with that
// ddt() at a large power of two (so that the difference quotient is exact to rounding).
struct NodeReference {
  struct Sum {
    double value = 0.0, scale = 0.0;  // scale: the sum of the terms' magnitudes
    void add(double v) {
      value += v;
      scale += std::fabs(v);
    }
  };
  std::vector<Sum> current, charge;                            // per net
  std::map<std::pair<uint32_t, uint32_t>, Sum> resist, react;  // (row, column) -> dI/dV, dQ/dV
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
  const double big = 1099511627776.0;  // 2^40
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
        if (w.inst == c.inst && c.flow && w.value != c.value)
          stamp(ref.charge, c.pos, c.neg, (w.value - c.value) / big * q);
  }
  return ref;
}

// Compares `R node v`, `Q node v`, `JR row col v`, `JQ row col v` lines (the --raw output
// of `model --nodes` and of the OSDI host) with the reference, scaled by `mfactor`.
// Every node must be reported, every reported Jacobian element must agree, and no
// element that is non-zero in the reference may be missing from the pattern.
// Do the node form's lines (`R node value`, ...) have rows for the nets alone: no ddt() is an unknown?
bool netsOnly(const std::string& text, const AmirModule& m) {
  return static_cast<size_t>(std::ranges::count_if(
             splitLines(text), [](const std::string& l) { return l.starts_with("R "); })) == m.nets.size();
}
std::string compareNodeForm(const NodeReference& ref, const std::string& text, double mfactor,
                            const std::string& which) {
  std::vector<double> current(ref.current.size(), 0.0), charge(ref.charge.size(), 0.0);
  std::vector<uint8_t> seenCurrent(ref.current.size(), 0), seenCharge(ref.charge.size(), 0);
  std::map<std::pair<uint32_t, uint32_t>, double> resist, react;
  for (const std::string& line : splitLines(text)) {
    std::vector<std::string> w = splitWords(line);
    if (w.empty()) continue;
    auto number = [&](size_t i) {
      return std::strtod(w[i].c_str(), nullptr);
    };
    auto index = [&](size_t i) {
      return static_cast<uint32_t>(std::strtoul(w[i].c_str(), nullptr, 10));
    };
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
      return std::format("    {}: current into node {} is {:.12g}, interpreter {:.12g}\n", which, i, current[i],
                         ref.current[i].value * mfactor);
    if (!sameValue(charge[i], ref.charge[i].value * mfactor, ref.charge[i].scale * std::fabs(mfactor)))
      return std::format("    {}: charge of node {} is {:.12g}, interpreter {:.12g}\n", which, i, charge[i],
                         ref.charge[i].value * mfactor);
  }
  for (int reactive = 0; reactive < 2; ++reactive) {
    const auto& got = reactive ? react : resist;
    const auto& want = reactive ? ref.react : ref.resist;
    const char* what = reactive ? "dQ/dV" : "dI/dV";
    for (const auto& [at, value] : got) {
      auto it = want.find(at);
      double expected = it == want.end() ? 0.0 : it->second.value * mfactor,
             scale = it == want.end() ? 0.0 : it->second.scale * std::fabs(mfactor);
      if (std::isinf(value))
        continue;  // the autodiff pass has 0 for an infinite slope (powSlope, sema/builtins.h); the machine below has it
      if (!sameValue(value, expected, scale))
        return std::format("    {}: {} at ({}, {}) is {:.12g}, interpreter {:.12g}\n", which, what, at.first, at.second,
                           value, expected);
    }
    for (const auto& [at, sum] : want)
      if (sum.value != 0.0 && !got.contains(at))
        return std::format(
            "    {}: {} at ({}, {}) is {:.12g} in the interpreter and missing from the Jacobian pattern\n", which, what,
            at.first, at.second, sum.value * mfactor);
  }
  return {};
}

// ---- compiled kernels against the reference interpreter --------------------------------------
// The file is built into a shared library with the real driver (with eval_point), loaded
// with dlopen, and every analog module's kernels are called next to AmirMachine::eval at
// the same sequence of points, each side starting from a reset instance:
//   a static point; accepted
//   a transient step, evaluated at two different iterates; the second accepted
//   a second, longer transient step; accepted
//   a static point again
// The points are the test's (or the testbench's) operating point, perturbed by a fixed
// pseudo-random sequence.
//
// eval_point: every element of the residual and the Jacobian must be the same double as
// the interpreter's (or NaN in both): the kernel mirrors the interpreter operation for
// operation, with two differences. An element that is NaN in the interpreter and a number
// in the kernel is counted (nanOnlyInInterpreter), not a failure: the kernel only carries the
// tangents a value can depend on. And where some value of the evaluation is infinite or NaN
// the kernel's element may be NaN alone: the interpreter keeps an infinite slope times a zero
// tangent 0, the kernel does not test for it (CfgFn::scaled).
//
// eval_nodes: the node form says the same thing in another shape. With the charges
// integrated by backward Euler against the accepted point, and the implicit unknowns
// (the derivatives) eliminated, its rows over the nets and branch flows must be the
// interpreter's residual and Jacobian for that step:
//   y* solves  RES_y + (CHG_y - CHG_y,acc) / dt = 0           (y = 0 when dt = 0)
//   residual = RES_x + (CHG_x - CHG_x,acc) / dt                at (x, y*)
//   jacobian = A_xx - A_xy A_yy^-1 A_yx,  A = JR + JQ / dt
// compared with a relative tolerance of 1e-9 of the magnitudes of the terms.
struct MachineComparison {
  uint32_t modules = 0, points = 0, nodeModules = 0;
  uint64_t values = 0, nanOnlyInInterpreter = 0;
  std::vector<std::string> gaps;  // "<module>: <what the kernels cannot compile>"
  std::string failure;            // the first difference
};

bool sameBits(double a, double b) {
  return (std::isnan(a) && std::isnan(b)) || std::memcmp(&a, &b, sizeof a) == 0;
}

// Solves A x = B in place for each column of B (A: n x n row-major, B: n x m). False if singular.
bool solveDense(std::vector<double> A, std::vector<double>& B, size_t n, size_t m) {
  for (size_t col = 0; col < n; ++col) {
    size_t pivot = col;
    for (size_t r = col + 1; r < n; ++r)
      if (std::fabs(A[r * n + col]) > std::fabs(A[pivot * n + col])) pivot = r;
    if (A[pivot * n + col] == 0.0) return false;
    if (pivot != col) {
      for (size_t c = 0; c < n; ++c) std::swap(A[col * n + c], A[pivot * n + c]);
      for (size_t c = 0; c < m; ++c) std::swap(B[col * m + c], B[pivot * m + c]);
    }
    for (size_t r = 0; r < n; ++r) {
      if (r == col) continue;
      double f = A[r * n + col] / A[col * n + col];
      if (f == 0.0) continue;
      for (size_t c = 0; c < n; ++c) A[r * n + c] -= f * A[col * n + c];
      for (size_t c = 0; c < m; ++c) B[r * m + c] -= f * B[col * m + c];
    }
  }
  for (size_t r = 0; r < n; ++r)
    for (size_t c = 0; c < m; ++c) B[r * m + c] /= A[r * n + r];
  return true;
}

// The run-time library's view of one instance (vams_env), kept as the machine keeps its
// own: a context, two states per operator site, the step.
struct KernelEnv {
  vams_env env{};
  vams_step step{};
  vams_ctx* ctx = nullptr;
  std::vector<vams_op_state> acc, next;
  explicit KernelEnv(const vams_model* m, std::string_view module) : acc(m->num_op_sites), next(m->num_op_sites) {
    if (!acc.empty()) std::memset(acc.data(), 0, acc.size() * sizeof(vams_op_state));
    if (!next.empty()) std::memset(next.data(), 0, next.size() * sizeof(vams_op_state));
    ctx = vams_ctx_new();
    std::string cell = "work." + std::string(module);
    vams_ctx_set_names(ctx, vams_str{module.data(), module.size()}, vams_str{cell.data(), cell.size()});
    env.step = &step;
    env.ctx = ctx;
    env.op_acc = acc.data();
    env.op_next = next.data();
  }
  ~KernelEnv() {
    for (auto* v : {&acc, &next})
      for (vams_op_state& st : *v) vams_op_state_free(&st);
    vams_ctx_free(ctx);
  }
  KernelEnv(const KernelEnv&) = delete;
  vams_env* at(double temperature, double abstime, double dt, AnalysisKind analysis) {
    step.abstime = abstime;
    step.dt = dt;
    step.temperature = temperature;
    step.analysis = static_cast<uint8_t>(analysis);
    step.iteration = 0;  // as MachinePoint's default
    env.retry_at = NAN;  // what a kernel that calls no operator leaves
    env.breakpoint = INFINITY;
    return &env;
  }
  void accept() {
    for (size_t k = 0; k < acc.size(); ++k) vams_op_state_copy(&acc[k], &next[k]);
    vams_ctx_accept(ctx);
    step.t_accepted = step.abstime;
    step.has_accepted = 1;
  }
  std::string text() const {
    vams_str t = vams_ctx_text(ctx);
    return std::string(t.ptr, t.len);
  }
};

// One instance of a module's node form, driven like the machine (see above).
struct NodeInstance {
  const vams_model* model;
  uint32_t U, N, Y;  // unknowns of the machine (nets + flows), nodes, implicit ones
  std::vector<double> P, prev, next, accCHG, RES, CHG, JR, JQ;
  KernelEnv kenv;
  AnalysisKind analysis = AnalysisKind::Dc;
  NodeInstance(const vams_model* m, uint32_t unknowns, std::vector<double> params, std::string_view module)
      : model(m), U(unknowns), N(m->num_nodes), Y(m->num_nodes - unknowns), P(std::move(params)), kenv(m, module) {
    prev.assign(m->num_state, 0.0);
    if (m->state_init) std::copy_n(m->state_init, m->num_state, prev.begin());
    next = prev;
    accCHG.assign(N, 0.0);
  }
  uint32_t call(const std::vector<double>& v, double temperature, double abstime) {
    RES.assign(N, 0.0);
    CHG.assign(N, 0.0);
    JR.assign(model->num_jac_entries, 0.0);
    JQ.assign(model->num_jac_entries, 0.0);
    std::vector<double> cache(model->num_cache + 1, 0.0);
    if (model->setup) model->setup(P.data(), temperature, cache.data());
    return model->eval_nodes(v.data(), P.data(), cache.data(), temperature, abstime, RES.data(), CHG.data(), JR.data(),
                             JQ.data(), prev.data(), next.data(), kenv.at(temperature, abstime, dtNow, analysis));
  }
  // The machine's residual and Jacobian at x for this dt; `failure` if it cannot be formed.
  uint32_t eval(const std::vector<double>& x, double temperature, double abstime, double dt, std::vector<double>& r,
                std::vector<double>& J, std::vector<double>& rScale, std::vector<double>& jScale,
                std::string& failure) {
    dtNow = dt;
    std::vector<double> v(N, 0.0);
    std::copy(x.begin(), x.end(), v.begin());
    uint32_t status = 0;
    if (dt > 0.0 &&
        Y !=
            0) {  // the derivatives: iterate y = (CHG_y(x, y) - CHG_y,acc) / dt (exact after one pass per level of nesting)
      for (int pass = 0; pass < 12; ++pass) {
        status = call(v, temperature, abstime);
        bool same = true;
        for (uint32_t k = U; k < N; ++k) {
          double y = (CHG[k] - accCHG[k]) / dt;
          same = same && sameBits(y, v[k]);
          v[k] = y;
        }
        if (same) break;
      }
    }
    status = call(v, temperature, abstime);
    const double inv = dt > 0.0 ? 1.0 / dt : 0.0;
    std::vector<double> A(size_t(N) * N, 0.0), S(size_t(N) * N, 0.0);  // JR + JQ / dt, and the magnitudes
    for (uint32_t k = 0; k < model->num_jac_entries; ++k) {
      const vams_jacobian_entry& e = model->jac_entries[k];
      size_t at = size_t(e.row) * N + e.col;
      if (e.flags & VAMS_JAC_RESIST) A[at] += JR[k], S[at] += std::fabs(JR[k]);
      if ((e.flags & VAMS_JAC_REACT) && dt > 0.0) A[at] += JQ[k] * inv, S[at] += std::fabs(JQ[k]) * inv;
    }
    r.assign(U, 0.0);
    rScale.assign(U, 0.0);
    for (uint32_t i = 0; i < U; ++i) {
      r[i] = RES[i];
      rScale[i] = std::fabs(RES[i]);
      if (dt > 0.0 && (CHG[i] != 0.0 || accCHG[i] != 0.0)) {
        r[i] += (CHG[i] - accCHG[i]) * inv;
        rScale[i] += (std::fabs(CHG[i]) + std::fabs(accCHG[i])) * inv;
      }
    }
    J.assign(size_t(U) * U, 0.0);
    jScale.assign(size_t(U) * U, 0.0);
    for (uint32_t i = 0; i < U; ++i)
      for (uint32_t j = 0; j < U; ++j) J[i * U + j] = A[size_t(i) * N + j], jScale[i * U + j] = S[size_t(i) * N + j];
    if (Y != 0) {  // - A_xy A_yy^-1 A_yx
      std::vector<double> Ayy(size_t(Y) * Y), Ayx(size_t(Y) * U);
      for (uint32_t i = 0; i < Y; ++i)
        for (uint32_t j = 0; j < Y; ++j) Ayy[i * Y + j] = A[size_t(U + i) * N + U + j];
      for (uint32_t i = 0; i < Y; ++i)
        for (uint32_t j = 0; j < U; ++j) Ayx[i * U + j] = A[size_t(U + i) * N + j];
      if (!solveDense(Ayy, Ayx, Y, U)) {
        failure = "the implicit rows of the node form are singular";
        return status;
      }
      for (uint32_t i = 0; i < U; ++i)
        for (uint32_t k = 0; k < Y; ++k) {
          double a = A[size_t(i) * N + U + k];
          if (a == 0.0) continue;
          for (uint32_t j = 0; j < U; ++j) {
            J[i * U + j] -= a * Ayx[k * U + j];
            jScale[i * U + j] += std::fabs(a * Ayx[k * U + j]);
          }
        }
    }
    return status;
  }
  void accept() {
    prev = next;
    accCHG = CHG;
    kenv.accept();
  }
  double dtNow = 0.0;
};

// `evalText`: the test's operating point ("a=1 b=0 r=2k"), may be empty.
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
    renderCompilationDiagnostics(c, RenderOptions{}, false, out.failure);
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
    if (std::string gap = cfgKernelGap(m, options.codegen.skipSysTasks); !gap.empty()) {
      out.gaps.push_back(std::string(c.strings.str(m.name)) + ": " + gap);
      continue;
    }
    models.push_back(i);
  }
  if (models.empty() || !out.gaps.empty()) return out;  // one module that cannot be compiled stops the library

  // A new name for every library: a library dlopen keeps loaded (dlclose may leave it, as
  // a sanitizer build's are) would be found again under the old name.
  static std::atomic<uint64_t> libraries{0};
  fs::path lib = libraryDir / std::format("kernel{}.so", libraries++);
  Options build = options;
  build.stopAfter = Stage::Emit;
  build.emit = EmitKind::SharedLib;
  build.dump.clear();
  build.output = lib.string();
  build.codegen.pointKernel = true;
  std::string text, err;
  if (runCompiler(build, text, err) != 0) {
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
    if (!model || !model->eval_point) {
      out.failure = "module `" + name + "`: the library has no eval_point (" +
                    (model && model->point_form_missing ? model->point_form_missing : "no descriptor") + ")\n";
      break;
    }
    const uint32_t U = static_cast<uint32_t>(m.nets.size() + m.flows.size());
    if (model->abi_version != VAMS_ABI_VERSION || model->num_flows != m.flows.size() ||
        (model->eval_nodes && model->num_nodes < U)) {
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
        double unit = static_cast<double>(static_cast<int64_t>(seed >> 11) % 2001 - 1000) / 1000.0;  // -1 .. 1
        x[i] += scale * unit * (i < m.nets.size() ? 0.05 * (1.0 + std::fabs(x0[i])) : 1e-4);
      }
      return x;
    };
    struct Step {
      double abstime, dt, scale;
      bool accept;
    };
    const Step steps[] = {{0.0, 0.0, 0.0, true},
                          {1e-3, 1e-3, 1.0, false},
                          {1e-3, 1e-3, 0.5, true},
                          {2.5e-3, 1.5e-3, 1.0, true},
                          {2.5e-3, 0.0, 0.25, false}};

    AmirMachine machine(m, c.strings);
    machine.trace = true;  // r.values
    machine.params = params;
    std::vector<double> prev(model->point_num_state + 1, 0.0), next, residual(U), jacobian(size_t(U) * U);
    if (model->state_init) std::copy_n(model->state_init, model->point_num_state, prev.begin());
    next = prev;
    std::optional<NodeInstance> nodes;
    if (model->eval_nodes) nodes.emplace(model, U, params, name);
    KernelEnv pointEnv(model, name);
    ++out.modules;
    out.nodeModules += nodes.has_value();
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
      const bool overflowed = std::ranges::any_of(r.values, [](double v) { return !std::isfinite(v); });
      std::fill(residual.begin(), residual.end(), 7.0);
      std::fill(jacobian.begin(), jacobian.end(), 7.0);
      vams_env* env = pointEnv.at(temperature, step.abstime, step.dt, p.analysis);
      uint32_t status = model->eval_point(x.data(), params.data(), temperature, step.abstime, step.dt, 0, prev.data(),
                                          next.data(), residual.data(), jacobian.data(), env);
      if (nodes) nodes->analysis = p.analysis;
      auto where = [&](const char* form) {
        return std::format("    module `{}`, {}, point {} (t = {}, dt = {}): ", name, form, s, step.abstime, step.dt);
      };
      vams_str ctxFailure = vams_ctx_failure(pointEnv.ctx);
      bool failed = (status & VAMS_STATUS_INDEX) != 0 || ctxFailure.len != 0, machineFailed = !r.failure.empty();
      if (failed || machineFailed) {
        if (failed != machineFailed)
          out.failure = where("eval_point") +
                        std::format("status {} from the kernel, the interpreter says `{}`\n", status, r.failure);
        break;  // both stopped at an index outside its array: nothing more to compare
      }
      // --fast-math lets LLVM reassociate: then the kernel is as close as the node form, not exact.
      const bool exact = !options.codegen.fastMath;
      auto same = [&](double a, double b) {
        return exact ? sameBits(a, b) : sameValue(a, b, 0.0, 1e-9);
      };
      for (size_t i = 0; i < U && out.failure.empty(); ++i)
        if (!same(residual[i], r.residual[i]))
          out.failure = where("eval_point") + std::format("residual[{}] is {:a} ({}), the interpreter has {:a} ({})\n",
                                                          i, residual[i], residual[i], r.residual[i], r.residual[i]);
      for (size_t i = 0; i < size_t(U) * U && out.failure.empty(); ++i) {
        if (same(jacobian[i], r.jacobian[i])) continue;
        if (std::isnan(r.jacobian[i]) && !std::isnan(jacobian[i])) {  // see above
          ++out.nanOnlyInInterpreter;
          continue;
        }
        if (std::isnan(jacobian[i]) && overflowed) continue;
        out.failure =
            where("eval_point") + std::format("jacobian[{}][{}] is {:a} ({}), the interpreter has {:a} ({})\n", i / U,
                                              i % U, jacobian[i], jacobian[i], r.jacobian[i], r.jacobian[i]);
      }
      if (out.failure.empty() && !options.codegen.skipSysTasks && pointEnv.text() != r.text)
        out.failure =
            where("eval_point") + std::format("printed\n{}\nthe interpreter printed\n{}\n", pointEnv.text(), r.text);
      if (out.failure.empty() &&
          (std::isnan(env->retry_at) != std::isnan(r.retryAt) ||
           (!std::isnan(r.retryAt) && env->retry_at != r.retryAt) || env->breakpoint != r.breakpoint))
        out.failure = where("eval_point") + std::format("retry at {}, breakpoint {}; the interpreter: {}, {}\n",
                                                        env->retry_at, env->breakpoint, r.retryAt, r.breakpoint);
      out.values += U + size_t(U) * U;
      if (nodes && out.failure.empty()) {
        std::vector<double> nr, nj, rScale, jScale;
        std::string why;
        uint32_t nodeStatus = nodes->eval(x, temperature, step.abstime, step.dt, nr, nj, rScale, jScale, why);
        if (!why.empty()) out.failure = where("eval_nodes") + why + "\n";
        if ((nodeStatus & VAMS_STATUS_INDEX) != (status & VAMS_STATUS_INDEX))
          out.failure = where("eval_nodes") + std::format("status {}, eval_point's is {}\n", nodeStatus, status);
        for (size_t i = 0; i < U && out.failure.empty(); ++i)
          if (!sameValue(nr[i], r.residual[i], rScale[i]))
            out.failure = where("eval_nodes") + std::format("row {} ({}) is {:.15g}, the interpreter has {:.15g}\n", i,
                                                            model->node_names[i], nr[i], r.residual[i]);
        for (size_t i = 0; i < size_t(U) * U && out.failure.empty(); ++i) {
          if (sameValue(nj[i], r.jacobian[i], jScale[i])) continue;
          // Not finite in the interpreter, a number in the kernel: inf * 0 there and a
          // structural zero here.
          if (!std::isfinite(r.jacobian[i]) && std::isfinite(nj[i])) continue;
          if (std::isnan(nj[i]) && overflowed) continue;
          out.failure = where("eval_nodes") +
                        std::format("d row {} ({}) / d {} ({}) is {:.15g}, the interpreter has {:.15g}\n", i / U,
                                    model->node_names[i / U], i % U, model->node_names[i % U], nj[i], r.jacobian[i]);
        }
        out.values += U + size_t(U) * U;
      }
      ++out.points;
      if (step.accept) {
        machine.accept();
        prev = next;
        pointEnv.accept();
        if (nodes) nodes->accept();
      }
    }
    if (!out.failure.empty()) break;
  }
  dlclose(handle);
  return out;
}

// The node form of `module` from a shared library of the same file (eval_nodes, a reset
// instance), at the nodes and parameters the words name, printed as the OSDI host's
// --raw prints it. For an OSDI device whose node form has unknowns besides the nets, which
// `check: backend` compares with the interpreter: the OSDI library must say the same.
std::expected<std::vector<std::pair<std::string, double>>, std::string> nodeFormFromLibrary(
    Options options, const std::string& module, const std::vector<std::string>& words, const fs::path& dir) {
  Options build = options;
  build.stopAfter = Stage::Emit;
  build.emit = EmitKind::SharedLib;
  build.dump.clear();
  build.output = (dir / "nodes.so").string();
  std::string text, err;
  if (runCompiler(build, text, err) != 0) return std::unexpected("cannot build the library:\n" + err);
  void* handle = dlopen(build.output.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) return std::unexpected(std::string("cannot load the library: ") + dlerror());
  struct Close {
    void* h;
    ~Close() { dlclose(h); }
  } close{handle};
  const vams_model* m = static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + module).c_str()));
  if (!m || !m->eval_nodes) return std::unexpected("the library has no node form for `" + module + "`");
  std::vector<double> V(m->num_nodes, 0.0), P(m->param_defaults, m->param_defaults + m->num_params),
      cache(m->num_cache + 1, 0.0);
  std::vector<double> RES(m->num_nodes), CHG(m->num_nodes), JR(m->num_jac_entries + 1), JQ(m->num_jac_entries + 1),
      prev(m->num_state + 1, 0.0), next(prev);
  double temperature = 300.15, mfactor = 1.0;
  for (int pass = 0; pass < 2; ++pass)  // model parameters first, then the instance's, which override them
    for (const std::string& w : words) {
      size_t eq = w.find('=');
      if (eq == std::string::npos) continue;
      bool instance = w.starts_with("inst.");
      if (instance != (pass == 1)) continue;
      std::string name = w.substr(instance ? 5 : 0, eq - (instance ? 5 : 0));
      double value = std::strtod(w.c_str() + eq + 1, nullptr);
      if (name == "$mfactor") mfactor = value;
      if (name == "$temperature") temperature = value;
      for (uint32_t i = 0; i < m->num_nodes; ++i)
        if (!instance && name == m->node_names[i]) V[i] = value;
      for (uint32_t i = 0; i < m->num_params; ++i)
        if (name == m->param_names[i]) P[i] = value;
    }
  if (m->setup) m->setup(P.data(), temperature, cache.data());
  m->eval_nodes(V.data(), P.data(), cache.data(), temperature, 0.0, RES.data(), CHG.data(), JR.data(), JQ.data(),
                prev.data(), next.data(), nullptr);
  std::vector<std::pair<std::string, double>> out;
  for (uint32_t i = 0; i < m->num_nodes; ++i) out.emplace_back(std::format("R {}", i), RES[i] * mfactor);
  for (uint32_t i = 0; i < m->num_nodes; ++i) out.emplace_back(std::format("Q {}", i), CHG[i] * mfactor);
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    const vams_jacobian_entry& e = m->jac_entries[k];
    if (e.flags & VAMS_JAC_RESIST) out.emplace_back(std::format("JR {} {}", e.row, e.col), JR[k] * mfactor);
    if (e.flags & VAMS_JAC_REACT) out.emplace_back(std::format("JQ {} {}", e.row, e.col), JQ[k] * mfactor);
  }
  return out;
}

// Golden test of a compiled program: build an executable with the real driver, run it
// with the `//@ run:` arguments and compare what it prints. It is run a second time with
// --batch, where the runtime drives many instances with varied inputs through the SIMD
// batch kernel and checks every one of them against the single-instance kernel.
Outcome runProgram(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                   std::set<std::string>& used, int& blessed) {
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
    std::string run =
        std::format("{0}/model{1}{2} > {0}/out{3}.txt 2> {0}/err.txt", dir.string(), mode, args, *mode ? "-batch" : "");
    if (std::system(run.c_str()) != 0)
      return fail(std::string("    the compiled program failed") + (*mode ? " in batch mode" : "") + ":\n" +
                  readFile(dir / "err.txt"));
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
    if (!m.flows.empty() || !amirKernelGap(m).empty()) continue;  // compared below only
    any = true;
    std::string name(c.strings.str(m.name));
    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
    fs::create_directories(dir);
    Options build = *options;
    build.stopAfter = Stage::Emit;
    build.emit = EmitKind::Executable;
    build.top = name;
    build.output = (dir / "model").string();
    std::string out, err;
    if (runCompiler(build, out, err) != 0) return fail("    cannot build the executable:\n" + err);
    std::string nodesPoint;
    for (const std::string& w : splitWords(t.eval)) nodesPoint += " '" + w + "'";
    auto nodesRun = [&](bool batch) {  // scalar: eval_nodes; batch: eval_nodes_batch, instance 0
      return std::format("{0}/model --raw --nodes{1}{2} > {0}/nodes{3}.txt 2> {0}/err.txt", dir.string(),
                         batch ? " --batch 37" : "", nodesPoint, batch ? "-batch" : "");
    };

    // The node form of the same executable (eval_nodes, and eval_nodes_resist and the
    // batch kernel against it inside the program). With a ddt() that is an unknown it is
    // compared with the interpreter below only.
    for (bool batch : {false, true}) {
      int status = exitStatus(std::system(nodesRun(batch).c_str()));
      if (status != 0)
        return fail(std::format("    `--nodes{}` failed with status {}:\n{}", batch ? " --batch" : "", status,
                                readFile(dir / "err.txt")));
      const std::string nodes = readFile(dir / (batch ? "nodes-batch.txt" : "nodes.txt"));
      if (!netsOnly(nodes, m)) continue;
      std::string bad =
          compareNodeForm(nodeReference(m, *point), nodes, 1.0, batch ? "node form, batch kernel" : "node form");
      if (!bad.empty()) return fail(bad);
    }
    fs::remove_all(dir);
  }
  // eval_point and eval_nodes of every module of the file against the reference interpreter.
  {
    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-{}", getpid());
    fs::create_directories(dir);
    MachineComparison cmp = kernelVsMachine(*options, t.eval, dir);
    fs::remove_all(dir);
    if (!cmp.failure.empty()) return fail("    compiled kernels against the interpreter:\n" + cmp.failure);
    for (const std::string& gap : cmp.gaps) return fail("    the kernels cannot compile " + gap + "\n");
    if (cmp.modules == 0) return fail("    no module was compared with the interpreter\n");
    any = true;
  }
  // A source with a testbench (`//!` lines): the executable runs it and prints what
  // `vamsc --run` prints, byte for byte, with the same exit status.
  if (readFile(path).find("//!") != std::string::npos) {
    std::vector<std::string> runArgs = {"-I", "stdlib", "--color=never", "--run", path.string()};
    auto run = parseArgs(runArgs);
    if (!run) return fail("    " + run.error() + "\n");
    std::string runOut, runErr;
    int runStatus = runCompiler(*run, runOut, runErr);
    fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-tb-{}", getpid());
    fs::create_directories(dir);
    std::vector<std::string> buildArgs = {
        "-I", "stdlib", "--color=never", "--emit=exe", "-o", (dir / "model").string(), path.string()};
    auto build = parseArgs(buildArgs);
    std::string out, err;
    if (!build || runCompiler(*build, out, err) != 0) return fail("    cannot build the testbench executable:\n" + err);
    int status = exitStatus(std::system(std::format("cd '{0}' && ./model > out.txt 2> err.txt", dir.string()).c_str()));
    std::string exeOut = readFile(dir / "out.txt"), exeErr = readFile(dir / "err.txt");
    fs::remove_all(dir);
    if (status != runStatus || exeOut != runOut || exeErr != runErr)
      return fail(
          std::format("    the testbench executable (status {}) differs from `vamsc --run` (status {}):\n--- "
                      "executable\n{}{}--- --run\n{}{}",
                      status, runStatus, exeOut, exeErr, runOut, runErr));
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
// An OSDI device has no unknown for the flow of a branch that the card alone makes a source of flow or a
// short: eliminates from the node form `want` the flows (rows from `nets` on) without an entry in `lines`.
// A source: flow - f(x) = 0 is solved for the flow; a short (no derivative by its own flow) adds nothing
// to its nodes. `point`: the evaluation's words; the flows' are in order.
void withoutFlows(std::vector<std::pair<std::string, double>>& want, const std::vector<std::string>& lines,
                  const std::vector<std::string>& point, size_t nets) {
  auto value = [&](const std::string& key) {
    for (const auto& [k, v] : want)
      if (k == key) return v;
    return 0.0;
  };
  auto has = [](const auto& list, const std::string& start, auto&& text) {
    return std::ranges::any_of(list, [&](const auto& e) { return text(e).starts_with(start); });
  };
  auto line = [](const std::string& l) {
    return l;
  };
  auto key = [](const auto& e) {
    return e.first + " ";
  };
  std::vector<double> given;
  for (const std::string& w : point)
    if (size_t eq = w.find('='); eq != std::string::npos && w.find('(') < eq)
      given.push_back(std::strtod(w.c_str() + eq + 1, nullptr));
  bool any = false;
  for (size_t f = 0; f < given.size(); ++f) {
    const std::string name = std::to_string(nets + f);
    if (has(lines, "JR " + name + " ", line) || !has(want, "JR " + name + " ", key)) continue;
    any = true;
    const double own = value("JR " + name + " " + name), left = value("R " + name);
    std::vector<std::pair<std::string, double>> out;
    auto gain = [&](const std::string& row, const std::string& col) {
      return own == 0.0 ? 0.0 : -value("JR " + row + " " + name) * value("JR " + name + " " + col) / own;
    };
    for (const auto& [k, v] : want) {
      std::vector<std::string> w = splitWords(k);
      if (w[1] == name) {
        if (w.size() == 2) out.emplace_back(k, 0.0);
      } else if (w.size() == 2) {
        out.emplace_back(k,
                         w[0] == "R" ? v - value("JR " + w[1] + " " + name) * (own == 0.0 ? given[f] : left / own) : v);
      } else if (w[2] != name) {
        out.emplace_back(k, w[0] == "JR" ? v + gain(w[1], w[2]) : v);
      }
    }
    for (const std::string& l : lines)  // the entries that only the elimination makes
      if (std::vector<std::string> w = splitWords(l); w[0] == "JR" && !has(out, "JR " + w[1] + " " + w[2] + " ", key))
        out.emplace_back("JR " + w[1] + " " + w[2], gain(w[1], w[2]));
    want = std::move(out);
  }
  if (any)  // in the library's order
    std::ranges::stable_sort(want, {}, [&](const auto& e) {
      return std::ranges::find_if(lines, [&](const std::string& l) { return l.starts_with(e.first + " "); }) -
             lines.begin();
    });
}

Outcome runOsdi(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
                std::set<std::string>& used, int& blessed) {
  static int linkerAvailable = -1;
  if (linkerAvailable < 0) linkerAvailable = std::system("cc --version > /dev/null 2>&1") == 0;
  if (!linkerAvailable) return {Outcome::Skip, "    no C compiler driver (`cc`) on PATH to link with\n"};
  std::string host;
  if (const char* env = std::getenv("VAMSC_OSDI_HOST")) host = env;
#ifdef VAMS_OSDI_HOST
  if (host.empty()) host = VAMS_OSDI_HOST;
#endif
  if (host.empty() || !fs::exists(host))
    return fail("    cannot find the OSDI host `" + host +
                "` (built from tests/host/osdi_host.c; set $VAMSC_OSDI_HOST)\n");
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
      if (w.find('(') < eq || w.starts_with("ddt"))
        continue;  // a branch flow or an implicit unknown: a node of the node form only
      if (!w.starts_with("inst.") || eq == std::string::npos) {
        modelPoint += (modelPoint.empty() ? "" : ",") + w;
        continue;
      }
      double value = std::strtod(w.c_str() + eq + 1, nullptr);
      if (w.substr(5, eq - 5) == "$mfactor")
        mfactor = value;
      else
        instance.emplace_back(w.substr(5, eq - 5), value);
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
        if (!found)
          return fail("    `inst." + name + "` is not a parameter of module `" + std::string(c.strings.str(m.name)) +
                      "`\n");
      }
      std::string run = std::format("'{0}' '{1}/model.osdi' --raw --device '{2}'{3} > '{1}/out.txt' 2> '{1}/err.txt'",
                                    host, dir.string(), c.strings.str(m.name), hostArgs);
      if (int status = exitStatus(std::system(run.c_str())); status != 0)
        return fail(std::format("    the OSDI host failed with status {}:\n{}", status, readFile(dir / "err.txt")));
      if (const std::string nodes = readFile(dir / "out.txt");
          m.flows.empty() && amirKernelGap(m).empty() && netsOnly(nodes, m)) {
        if (std::string bad = compareNodeForm(nodeReference(m, *point), nodes, mfactor, "OSDI library"); !bad.empty())
          return fail(bad);
        continue;
      }
      // Branch flows or implicit unknowns: the contract library's node form.
      auto want = nodeFormFromLibrary(*options, std::string(c.strings.str(m.name)), splitWords(t.eval), dir);
      if (!want) return fail("    " + want.error() + "\n");
      std::vector<std::string> lines = splitLines(readFile(dir / "out.txt"));
      withoutFlows(*want, lines, splitWords(t.eval), m.nets.size());
      if (lines.size() != want->size())
        return fail(
            std::format("    the OSDI host printed {} values, the node form has {}\n", lines.size(), want->size()));
      for (size_t i = 0; i < lines.size(); ++i) {
        const auto& [key, value] = (*want)[i];
        size_t cut = lines[i].rfind(' ');
        double got = std::strtod(lines[i].c_str() + cut + 1, nullptr);
        if (lines[i].substr(0, cut) != key || !sameValue(got, value, 0.0))
          return fail(std::format("    OSDI library: `{}`, the node form has `{} {:.17g}`\n", lines[i], key, value));
      }
    }
    if (!any) return fail("    no module accepted the `//@ eval:` point\n");
  }
  if (!t.run.empty()) {
    std::string args;
    for (const std::string& w : splitWords(t.run)) args += " '" + w + "'";
    std::string run =
        std::format("'{0}' '{1}/model.osdi'{2} > '{1}/out.txt' 2> '{1}/err.txt'", host, dir.string(), args);
    int status = exitStatus(std::system(run.c_str())), want = t.exitCode >= 0 ? t.exitCode : 0;
    if (status != want)
      return fail(std::format("    the OSDI host exited with status {} (expected {}):\n{}{}", status, want,
                              readFile(dir / "out.txt"), readFile(dir / "err.txt")));
    return compareOrBless(cfg, expectationPath(path, rev, "osdi.golden"), readFile(dir / "out.txt"), used, blessed);
  }
  return t.eval.empty() ? fail("    a `check: osdi` test needs `//@ eval:` or `//@ run:`\n") : Outcome{};
}

// ---- VPI applications (tests/vpi/) ---------------------------------------------------------------
//   //@ check: vpi
//   //@ run: app.c [more.c]       the applications, beside the design, each built as a shared library
//   //@ args: --top t            more arguments of `vamsc --run` (`{here}`: the test's directory)
// The design runs in a scratch directory under the vamsc binary with --vpi=<each library>;
// its standard output, then its standard error after `--- stderr ---`, must equal
// <name>.out.golden (paths below the project root are written relative to it). Then the same of
// the program of `--emit=exe --vpi=<each library>`, run elsewhere.
Outcome runVpi(const Config& cfg, const fs::path& path, const TestSpec& t, const std::string& rev,
               std::set<std::string>& used, int& blessed) {
  static int compilerAvailable = -1;
  if (compilerAvailable < 0) compilerAvailable = std::system("cc --version > /dev/null 2>&1") == 0;
  if (!compilerAvailable)
    return {Outcome::Skip, "    no C compiler driver (`cc`) on PATH to build the VPI application\n"};
  std::string vamsc;
  if (const char* env = std::getenv("VAMSC")) vamsc = env;
#ifdef VAMS_VAMSC
  if (vamsc.empty()) vamsc = VAMS_VAMSC;
#endif
  if (vamsc.empty() || !fs::exists(vamsc)) return fail("    cannot find the vamsc binary (set $VAMSC)\n");
  if (t.run.empty()) return fail("    a `check: vpi` test names its applications with `//@ run: app.c`\n");
  fs::path root = fs::current_path();
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-test-vpi-{}", getpid());
  fs::remove_all(dir);
  fs::create_directories(dir);
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(dir, ignored);
    }
  } cleanup{dir};
  std::string libs;
  for (const std::string& app : splitWords(t.run)) {
    fs::path src = root / path.parent_path() / app;
    fs::path lib = dir / (fs::path(app).stem().string() + ".so");
    std::string build = std::format(
        "cc -std=c99 -Wall -Wno-pedantic -shared -fPIC -I '{0}/include/vams/vpi' -I '{1}' '{2}' -o '{3}' > "
        "'{4}/cc.txt' 2>&1",
        root.string(), (root / path.parent_path()).string(), src.string(), lib.string(), dir.string());
    if (std::system(build.c_str()) != 0) return fail("    cannot build " + app + ":\n" + readFile(dir / "cc.txt"));
    libs += " '--vpi=" + lib.string() + "'";
  }
  std::string args, keys;  // keys: what a program has to be given again
  for (std::string a : t.args) {
    // `{here}` is the test's directory (the run is in a scratch directory): `--vpi-testbench={here}/app.c`.
    for (size_t at; (at = a.find("{here}")) != std::string::npos;)
      a.replace(at, 6, (root / path.parent_path()).string());
    args += " '" + a + "'";
    if (a.starts_with("--protect-")) keys += " '" + a + "'";
  }
  const fs::path away = dir / "away";
  fs::create_directories(away);
  const std::string compiler = std::format("cd '{0}' && '{1}' --color=never{2}{3} '{4}'", dir.string(), vamsc, args,
                                           libs, (root / path).string());
  for (const auto& [name, cmd] :
       {std::pair<std::string, std::string>{"", compiler + " --run"},
        {"the compiled program: ",
         std::format(
             "{} --emit=exe -o '{}/program' 2> cc.txt || {{ s=$?; cat cc.txt >&2; exit $s; }}; cd '{}' && ./program{}",
             compiler, away.string(), away.string(), keys)}}) {
    int status = exitStatus(
            std::system(std::format("({}) > '{}/out.txt' 2> '{}/err.txt'", cmd, dir.string(), dir.string()).c_str())),
        want = t.exitCode >= 0 ? t.exitCode : 0;
    std::string out = readFile(dir / "out.txt"), err = readFile(dir / "err.txt");
    if (status != want)
      return fail(std::format("    {}exited with status {} (expected {}):\n{}{}", name, status, want, out, err));
    std::string text = out + (err.empty() ? "" : "--- stderr ---\n" + err);
    for (std::string prefix : {dir.string() + "/", root.string() + "/"})
      for (size_t at; (at = text.find(prefix)) != std::string::npos;) text.erase(at, prefix.size());
    Config judged = cfg;
    judged.bless = cfg.bless && name.empty();
    if (Outcome o = compareOrBless(judged, expectationPath(path, rev, "out.golden"), text, used, blessed);
        o.kind != Outcome::Pass)
      return fail("    " + name + "\n" + o.detail);
  }
  return {};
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
//   diag: text                   the diagnostics contain this text
Outcome runIncremental(const fs::path& path) {
  std::vector<std::string> lines = splitLines(readFile(path));
  std::vector<std::string> args = {"-I", "stdlib", "--verify-each"};
  size_t i = 0;
  for (const std::string& line : lines) {  // `#@ args:` may appear anywhere before the first step
    if (line.starts_with("===")) break;
    size_t colon = line.find(':');
    if (line.starts_with("#@") && colon != std::string::npos && trim(line.substr(2, colon - 2)) == "args")
      for (std::string& w : splitWords(line.substr(colon + 1))) args.push_back(std::move(w));
  }
  std::unique_ptr<IncrementalSession> session;
  std::string root;
  std::vector<std::pair<std::string, std::string>> pending;  // file edits not yet applied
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
      std::string key = trim(line.substr(0, colon)),
                  value = colon == std::string::npos ? "" : trim(line.substr(colon + 1));
      auto where = [&] {
        return std::format("    build {} (re-ran: {}): ", step, r.ranSummary());
      };
      if (key == "errors") {
        if (r.errors != static_cast<uint32_t>(std::atoi(value.c_str())))
          return fail(where() + std::format("{} error(s), expected {}\n{}", r.errors, value, r.diagnostics));
      } else if (key == "output") {
        if (r.output.find(value) == std::string::npos)
          return fail(where() + "output does not contain `" + value + "`\n" + r.output);
      } else if (key == "diag") {
        if (r.diagnostics.find(value) == std::string::npos)
          return fail(where() + "diagnostics do not contain `" + value + "`\n" + r.diagnostics);
      } else if (key == "ran" || key == "not-ran") {
        for (const std::string& w : splitWords(value)) {
          size_t eq = w.find('=');
          std::string kind = w.substr(0, eq);
          auto it = std::ranges::find(kQueryNames, kind);
          if (it == std::end(kQueryNames)) return fail("    unknown query kind `" + kind + "`\n");
          uint32_t n = r.stats.executed[it - std::begin(kQueryNames)];
          if (key == "not-ran" && n != 0)
            return fail(where() + std::format("`{}` ran {} time(s), expected not to run\n", kind, n));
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

Outcome runCases(const fs::path& path, const TestSpec& t, const std::string& route, const std::string& only) {
  std::string prelude, report;
  struct Case {
    std::vector<std::string> head;
    std::string text;
  };
  std::vector<Case> cases;
  for (const std::string& line : splitLines(readFile(path))) {
    if (line.starts_with("//= "))
      cases.push_back({splitWords(std::string_view(line).substr(4)), ""});
    else if (!line.starts_with("//@"))
      (cases.empty() ? prelude : cases.back().text) += line + "\n";
  }
  if (cases.empty()) return fail("    no `//=` program\n");
  std::map<std::string, bool> known;  // cases listed in tests/lrm/routes.known for this route -> seen to differ
  if (route != "run")
    for (const std::string& line : splitLines(readFile(path.parent_path() / "routes.known")))
      if (const std::string first = line.substr(0, line.find(' ')), via = route + ":" + path.stem().string() + "/";
          first.starts_with(via))
        known[first.substr(via.size())] = false;
  const fs::path dir = fs::temp_directory_path() / std::format("vamsc-cases-{}", getpid());
  fs::create_directories(dir);
  for (const Case& c : cases) {
    std::string name = c.head[0], kind = c.head.size() > 1 ? c.head[1] : "";
    if (kind == "run") {
      if (route != "run") continue;
      kind = "ok";
    }
    const bool runs = kind == "ok" || kind == "fail";
    if ((!only.empty() && name.find(only) == std::string::npos) || (route != "run" && !runs)) continue;
    if (route == "osdi" && c.text.find("//! acsol") != std::string::npos)
      continue;  // OSDI has no small-signal sources: every solution is 0
    const fs::path file = dir / (name + path.extension().string());
    const size_t at = kind == "reject" ? 3 : 2;
    const bool alone = c.head.size() > at && c.head[at] == "alone";
    writeFile(file, (alone ? "" : prelude) + expandGrids(c.text));
    auto compile = [&](std::vector<std::string> args, std::string& out) {
      args.insert(args.begin(), {"-I", "stdlib", "-I", "tests/lrm/inputs", "--verify-each", "--color=never"});
      args.insert(args.end(), t.args.begin(), t.args.end());
      args.insert(args.end(), c.head.begin() + static_cast<std::ptrdiff_t>(std::min(at + alone, c.head.size())),
                  c.head.end());
      args.push_back(file.string());
      auto options = parseArgs(args);
      if (!options) {
        out = options.error();
        return 2;
      }
      std::string err;
      const int code = runCompiler(*options, out, err);
      out += err;
      return code;
    };
    std::string out;
    int code = 0;
    if (!runs || route == "run") {
      code = compile(runs ? std::vector<std::string>{"--run"} : std::vector<std::string>{}, out);
    } else {
      code = compile({"--emit=exe", "-O1", "-o", (dir / "m").string()}, out);
      std::string command = (dir / "m").string();
      if (!code && route != "exe") {
        const std::string lib = (dir / ("m." + route)).string();
        const bool isStatic = route == "static";  // an archive, linked into a library as a host would link it
        const std::string built = isStatic ? lib + ".a" : lib;
        code = compile({"--testbench-device",
                        route == "osdi" ? "--emit=osdi"
                        : isStatic      ? "--emit=lib"
                                        : "--emit=shared",
                        "-O1", "-o", built},
                       out);
        if (!code && isStatic) {
          const std::string at = fs::path(VAMS_VAMSC).parent_path().string();
          code = std::system(std::format("c++ -shared -o {0} -Wl,--whole-archive {1} -Wl,--no-whole-archive "
                                         "{2}/libvamsdev.a {2}/libvamsdig.a {2}/libvamssim.a -lm > {3}/out.txt 2>&1",
                                         lib, built, at, dir.string())
                                 .c_str());
          if (code) out += readFile(dir / "out.txt");
        }
        command += " --device=" + std::string(isStatic ? "lib" : route) + ":" + lib;
      }
      if (code && route == "osdi" && out.find("error[VA0902]") != std::string::npos &&
          (out.find("digital") != std::string::npos || out.find("without analog modules") != std::string::npos))
        continue;  // OSDI has no digital half
      if (!code) {
        const int status = std::system(std::format("{} > {}/out.txt 2>&1 < /dev/null", command, dir.string()).c_str());
        code = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
        out = readFile(dir / "out.txt");
        if (code == 70 && (out.find("no OSDI route") != std::string::npos ||
                           out.find("a Verilog design through a library device") != std::string::npos))
          continue;  // its testbench is a mixed-signal or a digital one
      }
    }
    bool good = false;
    if (kind == "ok")
      good = code == 0 && out.find("ok=1") != std::string::npos && out.find("ok=0") == std::string::npos;
    else if (kind == "fail")
      good = code > 0 && code < 126 && out.find("ok=0") == std::string::npos;
    else if (kind == "compile")
      good = code == 0;
    else if (kind == "reject")
      good = code == 1 && c.head.size() > 2 && out.find("error[" + c.head[2] + "]") != std::string::npos;
    if (auto k = known.find(name); k != known.end()) {
      k->second = true;
      if (good) report += "    " + name + ": listed in tests/lrm/routes.known, but works: remove the line\n";
      continue;
    }
    if (good) continue;
    report += std::format("    {}: expected {}{}, status {}\n", name, kind,
                          kind == "reject" && c.head.size() > 2 ? " " + c.head[2] : "", code);
    int shown = 0;
    const bool checks = out.find("ok=0") != std::string::npos;
    for (const std::string& l : splitLines(out))
      if (!trim(l).empty() && (!checks || l.find("ok=0") != std::string::npos) && shown++ < 6)
        report += "        " + l + "\n";
  }
  fs::remove_all(dir);
  if (only.empty())
    for (const auto& [name, seen] : known)
      if (!seen) report += "    " + name + ": listed in tests/lrm/routes.known, but there is no such program\n";
  return report.empty() ? Outcome{} : fail(report);
}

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

bool isTestSource(const fs::path& p) {
  std::string ext = p.extension().string();
  return ext == ".v" || ext == ".va" || ext == ".vams";
}

}  // namespace

// `vamsc-test --kernel-vs-machine [compiler options] file`: one line.
//   same M module(s) (K with a node form): P points, V values      gap <module>: <what cannot be compiled yet>
//   DIFF ...                                                        none: the file has no module with contributions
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
  std::cout << std::format("same {} module(s) ({} with a node form): {} points, {} values", cmp.modules,
                           cmp.nodeModules, cmp.points, cmp.values);
  if (cmp.nanOnlyInInterpreter)
    std::cout << std::format(", {} Jacobian elements NaN in the interpreter and a structural 0 in eval_point",
                             cmp.nanOnlyInInterpreter);
  std::cout << "\n";
  return 0;
}

// `vamsc-test --exe-vs-run`: the interpreter and the compiled program print the same.
// A source runs when it is Verilog or has a testbench (`//!` lines); other sources only
// compile (an analog model without a testbench has nothing `--run` could run). The real
// `vamsc` beside this program is spawned for both, each in a scratch directory of its own
// (a run may write files), with the source's `//@ args:` (without VPI applications: a
// compiled program cannot load one; `--param` goes to the program). A source whose args
// ask for an --emit only compiles. tests/exe_vs_run.known lists the sources known to
// differ, one per line with the reason; a listed source that no longer differs fails too
// (the list is kept exact).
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

static int exeVsRunMain(const std::string& self, const Config& cfg) {
  fs::path vamsc = fs::absolute(fs::path(self).parent_path() / "vamsc");
  if (chdir(cfg.root.c_str()) != 0 || !fs::exists("tests")) {
    std::cerr << "vamsc-test: `" << cfg.root << "` is not the project root (no tests/ directory)\n";
    return 2;
  }
  fs::path root = fs::absolute(".");
  const ScratchRoot scratch;
  std::vector<fs::path> sources;
  for (const char* d : {"tests/run", "tests/backend", "tests/mixed", "tests/vpi", "tests/bench/rtl"})
    for (const auto& entry : fs::recursive_directory_iterator(d))
      if (entry.is_regular_file() && isTestSource(entry.path()) &&
          entry.path().generic_string().find("/inputs/") == std::string::npos)
        sources.push_back(entry.path());
  std::ranges::sort(sources);
  auto quote = [](const std::string& w) {
    std::string q = "'";
    for (char c : w) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return q + "'";
  };
  std::map<std::string, std::string> known;  // source -> why it differs
  {
    std::istringstream in(readFile("tests/exe_vs_run.known"));
    for (std::string line; std::getline(in, line);) {
      line = trim(line);
      if (line.empty() || line[0] == '#') continue;
      size_t sp = line.find_first_of(" \t");
      known[line.substr(0, sp)] = sp == std::string::npos ? std::string() : trim(line.substr(sp));
    }
  }
  // The sources run in parallel (each in a scratch directory of its own); what they report
  // is printed in source order.
  struct Result {
    int same = 0, differ = 0, skipped = 0, expected = 0, stale = 0;
    std::string text;
  };
  std::vector<Result> results(sources.size());
  fs::path scratchBase = fs::temp_directory_path() / std::format("vamsc-exe-vs-run-{}", getpid());
  auto one = [&](size_t index) {
    const fs::path& path = sources[index];
    Result& res = results[index];
    int& same = res.same;
    int& differ = res.differ;
    int& skipped = res.skipped;
    int& expected = res.expected;
    int& stale = res.stale;
    std::ostringstream cout;
    fs::path scratch = scratchBase / std::to_string(index);
    struct Flush {
      std::ostringstream& o;
      std::string& t;
      ~Flush() { t = o.str(); }
    } flush{cout, res.text};
    std::string name = path.generic_string();
    if (!cfg.filter.empty() && name.find(cfg.filter) == std::string::npos) return;
    std::string source = readFile(path);
    if (path.extension() != ".v" && source.find("//!") == std::string::npos) {
      ++skipped;
      return;
    }
    TestSpec t = parseSpec(source, "");
    std::string common = quote(vamsc.string()) + " -I " + quote((root / "stdlib").string()) + " --color=never", params;
    bool compileOnly = false;
    for (size_t i = 0; i < t.args.size(); ++i) {
      const std::string& a = t.args[i];
      if (a.starts_with("--emit")) compileOnly = true;
      if (a == "--param" && i + 1 < t.args.size())
        params += " " + quote(a) + " " + quote(t.args[++i]);
      else if (a.starts_with("--param="))
        params += " " + quote(a);
      else if (a != "--run" && !a.starts_with("--vpi") && !a.starts_with("--stop-after") && !a.starts_with("--dump")) {
        // A path of the tree is written from the root; the two runs have their own directories.
        size_t eq = a.starts_with("-") ? a.find('=') + 1 : 0;
        std::error_code ec;
        bool path = a.find('/', eq) != std::string::npos && fs::exists(root / a.substr(eq), ec);
        common += " " + quote(path ? a.substr(0, eq) + (root / a.substr(eq)).string() : a);
      }
    }
    if (compileOnly) {
      ++skipped;
      return;
    }
    std::string file = quote((root / path).string());
    const std::string stdinOf = " < " + (t.input.empty() ? "/dev/null" : quote((root / t.input).string()));
    fs::path runDir = scratch / "run", exeDir = scratch / "exe";
    fs::remove_all(scratch);
    fs::create_directories(runDir);
    fs::create_directories(exeDir);
    int runStatus = exitStatus(std::system(std::format("cd {} && {}{} --run {} > out.txt 2> err.txt{}",
                                                       quote(runDir.string()), common, params, file, stdinOf)
                                               .c_str()));
    std::string runOut = readFile(runDir / "out.txt"), runErr = readFile(runDir / "err.txt");
    int status = exitStatus(std::system(
        std::format("cd {} && {} --emit=exe -o model {} > out.txt 2> err.txt", quote(exeDir.string()), common, file)
            .c_str()));
    if (status == 0)
      status = exitStatus(std::system(
          std::format("cd {} && ./model{} > out.txt 2> err.txt{}", quote(exeDir.string()), params, stdinOf).c_str()));
    std::string exeOut = readFile(exeDir / "out.txt"), exeErr = readFile(exeDir / "err.txt");
    // One comparison: `via` is "" for the program's own model, "lib:" / "osdi:" for the
    // library routes; a known difference is listed under that prefix and the source's name.
    auto judge = [&](const std::string& via, int st, const std::string& o, const std::string& e,
                     const std::string& runO, const std::string& what) {
      bool equal = st == runStatus && o == runO && e == runErr;
      auto k = known.find(via + name);
      if (equal) {
        ++same;
        if (k != known.end()) {
          ++stale;
          cout << "STALE " << via << name << ": listed in tests/exe_vs_run.known, but " << what
               << " and --run agree now (remove the line)\n";
        }
        return;
      }
      if (k != known.end()) {
        ++expected;
        return;
      }
      ++differ;
      auto head = [](const std::string& s) {
        return s.size() > 1500 ? s.substr(0, 1500) + "...\n" : s;
      };
      cout << std::format("DIFF  {}{}\n--- {} (status {})\n{}{}--- vamsc --run (status {})\n{}{}", via, name, what, st,
                          head(o), head(e), runStatus, head(runO), head(runErr));
    };
    judge("", status, exeOut, exeErr, runOut, "compiled program");
    // A Verilog program again with two threads; a large design (tests/bench/rtl) also compiled
    // without the static schedule, as the event queue alone runs it.
    auto again = [&](const std::string& via, const char* env, bool rebuild, const std::string& what) {
      const std::string e = env, in = quote(exeDir.string());
      int st = 0;
      if (rebuild)
        st = exitStatus(std::system(
            std::format("cd {} && {} {} --emit=exe -o model {} > aout.txt 2> aerr.txt", in, e, common, file).c_str()));
      if (st == 0)
        st = exitStatus(
            std::system(std::format("cd {} && {} ./model{} > aout.txt 2> aerr.txt{}", in, e, params, stdinOf).c_str()));
      judge(via, st, readFile(exeDir / "aout.txt"), readFile(exeDir / "aerr.txt"), runOut, what);
    };
    if (path.extension() == ".v" && status == 0) {
      again("threads:", "VAMSC_DIG_THREADS=2", false, "the program with two threads");
      if (name.starts_with("tests/bench/"))
        again("events:", "VAMSC_DIG_PLAN=0", true, "the program without the static schedule");
    }
    // The two libraries of the same source (an analog testbench or a split Verilog-AMS
    // design; a Verilog design has no library route), loaded by the program with --device
    // and driven through the device contract and through OSDI (analog only). Through OSDI the text of a point is printed when the
    // library logs it, after the point's numbers: both transcripts are compared with each
    // point's text moved behind its numbers (osdiOrder).
    if (path.extension() == ".v" || status != 0 ||
        exeErr.find("not supported by the reference runner") != std::string::npos) {
      fs::remove_all(scratch);
      return;
    }
    bool hasDigitalHalf = false;
    auto osdiOnly = [](const char* kind) {
      return std::string(kind) == "osdi";
    };
    // `plain`: the library as a user builds it, without --testbench-device: of a design with a
    // digital half, whose instances do not depend on what the testbench asks for.
    for (const char* kind : {"lib", "osdi", "plain"}) {
      const bool plain = std::string(kind) == "plain";
      if (plain && !hasDigitalHalf) continue;
      std::string lib = std::string(kind) == "osdi" ? "model.osdi" : "libmodel.so";
      int st = exitStatus(std::system(std::format("cd {} && {} --emit={}{} -o {} {} > lout.txt 2> lerr.txt",
                                                  quote(exeDir.string()), common, osdiOnly(kind) ? "osdi" : "shared",
                                                  plain ? "" : " --testbench-device", lib, file)
                                          .c_str()));
      std::string lo = readFile(exeDir / "lout.txt"), le = readFile(exeDir / "lerr.txt");
      // a split design: no OSDI route (an OSDI device is analog only)
      if (st != 0 && osdiOnly(kind) &&
          ((lo + le).find("the digital half of a mixed-signal design") != std::string::npos ||
           (lo + le).find("a Verilog-AMS design without analog modules") != std::string::npos)) {
        hasDigitalHalf = true;
        continue;
      }
      if (st == 0) {
        st = exitStatus(std::system(std::format("cd {} && ./model{} --device={}:./{} > lout.txt 2> lerr.txt",
                                                quote(exeDir.string()), params, plain ? "lib" : kind, lib)
                                        .c_str()));
        lo = readFile(exeDir / "lout.txt"), le = readFile(exeDir / "lerr.txt");
      }
      // Its halves share nothing: the digital one is a model of its own (vams_digital), which this program does not
      // drive (unittests/test_backend.cpp does).
      if (plain && le.find("the library has no digital half") != std::string::npos) continue;
      bool osdi = std::string(kind) == "osdi";
      judge(std::string(kind) + ":", st, osdi ? osdiOrder(lo) : lo, le, osdi ? osdiOrder(runOut) : runOut,
            plain ? std::string("the program through a library built without --testbench-device")
                  : std::string("the program through --device=") + kind);
    }
    fs::remove_all(scratch);
  };
  {
    unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    if (const char* j = std::getenv("VAMSC_TEST_JOBS")) threads = std::max(1, std::atoi(j));
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; ++t)
      pool.emplace_back([&] {
        for (size_t idx; (idx = next.fetch_add(1)) < sources.size();) one(idx);
      });
    for (std::thread& t : pool) t.join();
  }
  int same = 0, differ = 0, skipped = 0, expected = 0, stale = 0;
  for (const Result& r : results) {
    std::cout << r.text;
    same += r.same, differ += r.differ, skipped += r.skipped, expected += r.expected, stale += r.stale;
  }
  fs::remove_all(scratchBase);
  std::cout << std::format(
      "exe, threads, events, lib, osdi, plain vs --run: {} same, {} differ, {} known to differ "
      "(tests/exe_vs_run.known), {} only compile\n",
      same, differ, expected, skipped);
  return differ || stale ? 1 : 0;
}

int main(int argc, char** argv) {
  Config cfg;
  if (argc > 1 && std::string(argv[1]) == "--kernel-vs-machine")
    return kernelVsMachineMain(std::vector<std::string>(argv + 2, argv + argc));
  std::string route = "run", only;
  if (argc > 1 && std::string(argv[1]) == "--cases" && argc > 2) {  // tests/lrm/ through one route
    route = argv[2];
    argv += 2, argc -= 2;
    cfg.filter = "tests/lrm/";
  }
  if (argc > 1 && std::string(argv[1]) == "--exe-vs-run") {
    for (int i = 2; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--root" && i + 1 < argc)
        cfg.root = argv[++i];
      else if (a == "--filter" && i + 1 < argc)
        cfg.filter = argv[++i];
      else {
        std::cerr << "usage: vamsc-test --exe-vs-run [--root <project dir>] [--filter <substring>]\n";
        return 2;
      }
    }
    return exeVsRunMain(argv[0], cfg);
  }
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--bless")
      cfg.bless = true;
    else if (a == "--list")
      cfg.list = true;
    else if (a == "--root" && i + 1 < argc)
      cfg.root = argv[++i];
    else if (a == "--filter" && i + 1 < argc)
      cfg.filter = argv[++i];
    else if (a == "--case" && i + 1 < argc)
      only = argv[++i];
    else {
      std::cerr << "usage: vamsc-test [--cases run|exe|lib|static|osdi] [--root <project dir>] [--bless] [--filter "
                   "<substring>] [--case <substring>] [--list]\n";
      return 2;
    }
  }
  // Run from the project root so that every path in every expectation file is relative.
  if (chdir(cfg.root.c_str()) != 0 || !fs::exists("tests")) {
    std::cerr << "vamsc-test: `" << cfg.root << "` is not the project root (no tests/ directory)\n";
    return 2;
  }

  // ... but not in it: a test may write files.
  const ScratchRoot scratch;

  std::vector<fs::path> tests;
  for (const auto& entry : fs::recursive_directory_iterator("tests")) {
    const fs::path& p = entry.path();
    std::string s = p.generic_string();
    // inputs/ holds include files, fuzz/ and bench/ have their own drivers.
    if (s.find("/inputs/") != std::string::npos || s.starts_with("tests/fuzz/") || s.starts_with("tests/bench/"))
      continue;
    if (entry.is_regular_file() && (isTestSource(p) || p.extension() == ".inc")) tests.push_back(p);
  }
  std::ranges::sort(tests);

  std::set<std::string> used;
  std::map<std::string, std::pair<int, int>> perSuite;  // suite -> (passed, failed)
  int passed = 0, failed = 0, skipped = 0, blessed = 0;
  for (const fs::path& path : tests) {
    std::string name = path.generic_string();
    if (!cfg.filter.empty() && name.find(cfg.filter) == std::string::npos) continue;
    if (cfg.list) {
      std::cout << name << "\n";
      continue;
    }
    std::string suite = fs::path(name).parent_path().generic_string();
    std::vector<std::pair<std::string, Outcome>> results;  // (revision, outcome)
    if (path.extension() == ".inc") {
      results.emplace_back("", runIncremental(path));
    } else {
      std::string source = readFile(path);
      TestSpec base = parseSpec(source, "");
      if (!base.any)
        results.emplace_back("", fail("    no `//@` directives: say how this test is checked (see tests/README.md)\n"));
      std::vector<std::string> revisions = base.revisions.empty() ? std::vector<std::string>{""} : base.revisions;
      for (const std::string& rev : revisions) {
        if (!base.any) break;
        TestSpec t = parseSpec(source, rev);
        Outcome o;
        if (!t.input.empty() && !std::freopen(t.input.c_str(), "r", stdin))
          o = fail("    cannot read " + t.input + "\n");
        else if (t.check == "golden")
          o = runGolden(cfg, path, t, rev, used, blessed);
        else if (t.check == "ui")
          o = runUi(cfg, path, t, rev, used, blessed);
        else if (t.check == "filecheck")
          o = runFileCheck(path, t);
        else if (t.check == "numeric")
          o = runNumeric(path, t);
        else if (t.check == "backend")
          o = runBackend(path, t);
        else if (t.check == "osdi")
          o = runOsdi(cfg, path, t, rev, used, blessed);
        else if (t.check == "run")
          o = runProgram(cfg, path, t, rev, used, blessed);
        else if (t.check == "vpi")
          o = runVpi(cfg, path, t, rev, used, blessed);
        else if (t.check == "cases")
          o = runCases(path, t, route, only);
        else
          o = fail("    unknown `//@ check: " + t.check + "`\n");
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
    std::cout << std::format("{:<22} {:>3} passed{}\n", suite, counts.first,
                             counts.second ? std::format(", {} FAILED", counts.second) : "");
  std::cout << std::format("{} passed, {} failed, {} skipped", passed, failed, skipped);
  if (cfg.bless) std::cout << std::format(", {} expectation file(s) rewritten", blessed);
  std::cout << "\n";
  return failed ? 1 : 0;
}
