// Checks of what the compiler prints: whole texts (golden), diagnostics at their places (ui), IR by
// patterns (filecheck), and the Jacobian against finite differences (numeric).
#include <algorithm>

#include "harness.h"
#include "vams/run/digital_run.h"

namespace {
std::string collapseSpaces(const std::string& s) {
  std::string out;
  for (char c : trim(s)) {
    if ((c == ' ' || c == '\t') && !out.empty() && out.back() == ' ') continue;
    out += c == '\t' ? ' ' : c;
  }
  return out;
}
}  // namespace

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
