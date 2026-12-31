#include "vams/sim/testbench.h"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <algorithm>

#include "vams/sim/format.h"

namespace vams {
namespace {

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

// Splits at top-level commas: a comma inside parentheses or brackets does not split.
std::vector<std::string_view> splitTopLevel(std::string_view s, char sep = ',') {
  std::vector<std::string_view> parts;
  int depth = 0;
  size_t start = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == '(' || c == '[' || c == '<')
      ++depth;
    else if (c == ')' || c == ']' || c == '>')
      --depth;
    else if (c == sep && depth == 0) {
      parts.push_back(trim(s.substr(start, i - start)));
      start = i + 1;
    }
  }
  parts.push_back(trim(s.substr(start)));
  return parts;
}

bool parseUnknown(std::string_view text, TbUnknown& out, std::string& why) {
  text = trim(text);
  out = TbUnknown();
  out.text = std::string(text);
  auto isName = [](std::string_view n) {
    if (n.empty()) return false;
    for (char c : n)
      if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' || c == '.' || c == '[' || c == ']' ||
            c == '\\'))
        return false;
    return true;
  };
  auto inner = [&](size_t prefix) {
    return trim(text.substr(prefix, text.size() - prefix - 1));
  };
  if (text.size() > 3 && (text.starts_with("V(") || text.starts_with("x[")) &&
      (text.back() == ')' || text.back() == ']')) {
    std::string_view body = inner(2);
    std::vector<std::string_view> names = splitTopLevel(body);
    if (names.size() != 1) {
      why = "`" + std::string(text) + "`: a branch potential is not an unknown (name one net: `V(a)`)";
      return false;
    }
    if (!isName(names[0])) {
      why = "`" + std::string(text) + "`: expected a net name";
      return false;
    }
    out.kind = TbUnknown::Potential;
    out.a = std::string(names[0]);
    return true;
  }
  if (text.size() > 3 && text.starts_with("I(") && text.back() == ')') {
    std::string_view body = inner(2);
    if (body.size() > 2 && body.front() == '<' && body.back() == '>') {
      out.kind = TbUnknown::PortFlow;
      out.a = std::string(trim(body.substr(1, body.size() - 2)));
      if (!isName(out.a)) {
        why = "`" + std::string(text) + "`: expected a port name";
        return false;
      }
      return true;
    }
    std::vector<std::string_view> names = splitTopLevel(body);
    if (names.empty() || names.size() > 2 || !isName(names[0]) || (names.size() == 2 && !isName(names[1]))) {
      why = "`" + std::string(text) + "`: expected `I(a,b)` or `I(a)`";
      return false;
    }
    out.kind = TbUnknown::Flow;
    out.a = std::string(names[0]);
    if (names.size() == 2) out.b = std::string(names[1]);
    return true;
  }
  // The reference's own name for a flow unknown: `flow(a,b)` with the punctuation written
  // as Z-escapes (`flowZ28aZ2cbZ29`).
  if (text.starts_with("flowZ28") && text.ends_with("Z29")) {
    std::string plain;
    for (size_t i = 4; i < text.size();) {
      if (text[i] == 'Z' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
          std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
        plain += static_cast<char>(std::stoi(std::string(text.substr(i + 1, 2)), nullptr, 16));
        i += 3;
      } else {
        plain += text[i++];
      }
    }
    TbUnknown flow;
    if (parseUnknown("I" + plain, flow, why)) {
      out = flow;
      out.text = std::string(text);
      return true;
    }
    return false;
  }
  if (isName(text)) {
    out.kind = TbUnknown::Potential;
    out.a = std::string(text);
    return true;
  }
  why = "`" + std::string(text) + "`: expected an unknown: a net name, `V(a)`, `I(a,b)` or `I(a)`";
  return false;
}

bool parseList(std::string_view text, std::vector<double>& out, std::string& why) {
  for (std::string_view item : splitTopLevel(text)) {
    if (item.empty()) continue;  // empty items are skipped
    double v;
    if (!parseTbNumber(item, v)) {
      why = "`" + std::string(item) + "` is not a number";
      return false;
    }
    out.push_back(v);
  }
  if (out.empty()) {
    why = "expected at least one number";
    return false;
  }
  return true;
}

// Directives only the grading harness reads.
bool harnessOnly(std::string_view kw) {
  static constexpr std::string_view kIgnored[] = {
      "reject",     "reject-only", "reject-run",       "neighbour", "warn",      "nowarn", "checks", "exit",      "lrm",
      "lrm-reject", "inherited",   "inherited-reject", "xfail",     "fd-exempt", "stdout", "expect", "diagnostic"};
  for (std::string_view k : kIgnored)
    if (k == kw) return true;
  return false;
}
// Directives of the vocabulary that assert something about the model and that the
// runner cannot check yet.
bool notImplemented(std::string_view kw) {
  static constexpr std::string_view kLater[] = {"qsite"};
  for (std::string_view k : kLater)
    if (k == kw) return true;
  return false;
}

}  // namespace

// A noise_table file (LRM 4.6.4.3): (frequency, power) pairs as numbers separated by white
// space; `#` starts a comment to the end of the line.
bool readNoiseTable(const std::string& file, std::vector<std::pair<double, double>>& points, std::string& why) {
  FILE* f = std::fopen(file.c_str(), "r");
  if (!f) {
    why = "the noise_table file `" + file + "` (it cannot be opened)";
    return false;
  }
  std::string text;
  char buf[4096];
  for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
  std::fclose(f);
  std::vector<double> nums;
  size_t at = 0;
  while (at < text.size()) {
    char ch = text[at];
    if (ch == '#') {
      while (at < text.size() && text[at] != '\n') ++at;
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(ch)) || ch == ',') {
      ++at;
      continue;
    }
    size_t end = at;
    while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end])) && text[end] != '#' &&
           text[end] != ',')
      ++end;
    double v = 0.0;
    if (!parseTbNumber(std::string_view(text).substr(at, end - at), v)) {
      why = "the noise_table file `" + file + "` (`" + text.substr(at, end - at) + "` is not a number)";
      return false;
    }
    nums.push_back(v);
    at = end;
  }
  if (nums.size() % 2) {
    why = "the noise_table file `" + file + "` (an odd count of numbers)";
    return false;
  }
  for (size_t k = 0; k < nums.size(); k += 2) points.emplace_back(nums[k], nums[k + 1]);
  return true;
}

bool parseTbNumber(std::string_view text, double& out) {
  text = trim(text);
  if (text.empty()) return false;
  // digits followed by one scale letter: the suffix becomes an exponent before the
  // single decimal-to-double conversion.
  static constexpr struct {
    char letter;
    int exponent;
  } kScale[] = {{'T', 12}, {'G', 9},  {'M', 6},   {'K', 3},   {'k', 3},  {'m', -3},
                {'u', -6}, {'n', -9}, {'p', -12}, {'f', -15}, {'a', -18}};
  std::string number(text);
  for (const auto& s : kScale)
    if (text.back() == s.letter && text.size() > 1) {
      number = std::string(text.substr(0, text.size() - 1));
      if (number.find_first_of("eE") != std::string::npos) return false;
      number += "e" + std::to_string(s.exponent);
      break;
    }
  const char* begin = number.data();
  const char* end = begin + number.size();
  if (*begin == '+') ++begin;
  auto r = std::from_chars(begin, end, out);
  return r.ec == std::errc() && r.ptr == end && begin != end;
}

namespace {

// One `//!` line at a time into the testbench: a function per directive, found in kDirectives. `kw_` is the directive's
// name, `rest_` its operands.
class DirectiveReader {
 public:
  explicit DirectiveReader(Testbench& to) : tb(to) {}
  bool read(std::string_view kw, std::string_view rest, uint32_t line);
  bool finish();      // after the last line: what directives need of each other
  std::string error;  // why a line was refused

 private:
  Testbench& tb;
  std::string_view kw, rest;
  uint32_t lineNo = 0;
  std::string why;

  bool fail(std::string message) {
    error = std::move(message);
    return false;
  }

  bool parameter(std::string_view item, TbParam& p) {
    const size_t eq = item.find('=');
    if (eq == std::string_view::npos) return fail("`" + std::string(kw) + "`: expected NAME = value");
    p.name = std::string(trim(item.substr(0, eq)));
    p.line = lineNo;
    if (p.name.empty()) return fail("`" + std::string(kw) + "`: expected a parameter name before `=`");
    return parseList(item.substr(eq + 1), p.values, why) || fail("`" + std::string(kw) + " " + p.name + "`: " + why);
  }
  bool param() {
    for (std::string_view item : splitTopLevel(rest)) {
      TbParam p;
      if (!parameter(item, p)) return false;
      if (p.values.size() != 1) return fail("`param " + p.name + "`: expected one value");
      tb.params.push_back(std::move(p));
    }
    return true;
  }
  bool psweep() {  // one parameter with a list
    TbParam p;
    if (!parameter(rest, p)) return false;
    tb.sweepOrder.push_back({true, static_cast<uint32_t>(tb.psweeps.size())});
    tb.psweeps.push_back(std::move(p));
    return true;
  }

  bool bias() {
    for (std::string_view item : splitTopLevel(rest)) {
      size_t eq = item.find('=');
      if (eq == std::string_view::npos) return fail("`bias`: expected UNKNOWN = value");
      TbBinding b;
      b.line = lineNo;
      if (!parseUnknown(item.substr(0, eq), b.unknown, why)) return fail("`bias`: " + why);
      double v;
      if (!parseTbNumber(item.substr(eq + 1), v))
        return fail("`bias " + b.unknown.text + "`: `" + std::string(trim(item.substr(eq + 1))) + "` is not a number");
      b.values.push_back(v);
      tb.biases.push_back(std::move(b));
    }
    return true;
  }

  bool sweep() {
    size_t eq = rest.find('=');
    if (eq == std::string_view::npos) return fail("`" + std::string(kw) + "`: expected UNKNOWN = v1, v2, ...");
    TbBinding b;
    b.line = lineNo;
    if (!parseUnknown(rest.substr(0, eq), b.unknown, why)) return fail("`" + std::string(kw) + "`: " + why);
    if (!parseList(rest.substr(eq + 1), b.values, why))
      return fail("`" + std::string(kw) + " " + b.unknown.text + "`: " + why);
    if (kw == "sweep") {
      tb.sweepOrder.push_back({false, static_cast<uint32_t>(tb.sweeps.size())});
      tb.sweeps.push_back(std::move(b));
    } else {
      tb.waves.push_back(std::move(b));
    }
    return true;
  }

  bool frequencies() {
    if (!parseList(rest, tb.frequencies, why)) return fail("`frequencies`: " + why);
    for (double f : tb.frequencies)
      if (!std::isfinite(f) || f < 0) return fail("`frequencies`: a frequency is finite and not negative");
    return true;
  }

  bool acSweep() {
    std::vector<std::string_view> words;
    for (std::string_view w : splitTopLevel(rest, ' '))
      if (!w.empty()) words.push_back(w);
    double n = 0, f1 = 0, f2 = 0;
    if (words.size() != 4 || (words[0] != "dec" && words[0] != "oct" && words[0] != "lin") ||
        !parseTbNumber(words[1], n) || !parseTbNumber(words[2], f1) || !parseTbNumber(words[3], f2) ||
        n != std::floor(n) || !(n >= 1 && n <= 1e6) || !(f2 >= f1) || !std::isfinite(f2) ||
        !(words[0] == "lin" ? f1 >= 0 : f1 > 0))
      return fail("`acsweep`: expected dec|oct|lin N F1 F2, N points a decade, an octave or in all, F1 <= F2");
    if (words[0] == "lin") {
      for (double k = 0; k + 1 < n; ++k) tb.frequencies.push_back(f1 + (f2 - f1) * k / (n - 1));
    } else {
      const double base = words[0] == "dec" ? 10.0 : 2.0;
      for (double k = 0, f = f1; f < f2 * (1 - 1e-9); f = f1 * std::pow(base, ++k / n)) {
        if (k > 1e6) return fail("`acsweep`: more than a million frequencies");
        tb.frequencies.push_back(f);
      }
    }
    tb.frequencies.push_back(f2);
    return true;
  }

  bool noiseSolution() {
    TbNoiseSol s;
    s.line = lineNo;
    std::vector<std::string_view> words;
    for (std::string_view w : splitTopLevel(rest, ' '))
      if (!w.empty()) words.push_back(w);
    if (words.empty()) return fail("`noisesol`: expected V(p) or V(p,n)");
    s.head = std::string(words[0]);
    auto unknown = [&](std::string_view text, std::string& name) {
      TbUnknown u;
      if (!parseUnknown(text, u, why)) return false;
      return name = std::string(text), true;
    };
    std::vector<std::string_view> nets;
    if (words[0].starts_with("V(") && words[0].ends_with(")"))
      nets = splitTopLevel(words[0].substr(2, words[0].size() - 3));
    const bool good = nets.size() == 2 ? unknown(nets[0], s.p) && unknown(nets[1], s.n) : unknown(words[0], s.p);
    if (!good) return fail("`noisesol`: " + why);
    for (size_t k = 1; k < words.size(); ++k) {
      const size_t eq = words[k].find('=');
      const std::string_view key = words[k].substr(0, eq),
                             value = eq == std::string_view::npos ? std::string_view() : words[k].substr(eq + 1);
      if (key == "input") {
        if (!unknown(value, s.input)) return fail("`noisesol`: " + why);
        continue;
      }
      double* to = key == "f"       ? &s.f
                   : key == "psd"   ? &s.psd
                   : key == "inpsd" ? &s.inpsd
                   : key == "total" ? &s.total
                   : key == "rtol"  ? &s.rtol
                                    : nullptr;
      if (!to || !parseTbNumber(value, *to))
        return fail("`noisesol`: `" + std::string(words[k]) + "`: expected input=, f=, psd=, inpsd=, total= or rtol=");
      if (key == "f") s.fText = std::string(value);
    }
    if (std::isnan(s.f) != (std::isnan(s.psd) && std::isnan(s.inpsd)))
      return fail("`noisesol`: f= goes with psd= or inpsd=");
    if (!std::isnan(s.inpsd) && s.input.empty()) return fail("`noisesol`: inpsd= needs input=");
    tb.noiseSols.push_back(std::move(s));
    return true;
  }

  bool acRow() {
    // acsol (x[,y]) f=F re=R im=I [tol=T];  acdyn (row,col) f=F re=R im=I [tol=T];
    // acstim (row,col) [name=N] [mag=M] [phase=P]
    TbAcRow a;
    a.line = lineNo;
    a.text = std::string(rest);
    if (!rest.starts_with("(")) return fail("`" + std::string(kw) + "`: expected `(row,col)`");
    size_t close = std::string_view::npos, comma = std::string_view::npos;  // names may hold both: `(I(a,b))`
    int depth = 0;
    for (size_t i = 0; i < rest.size() && close == std::string_view::npos; ++i) {
      if (rest[i] == '(')
        ++depth;
      else if (rest[i] == ')' && --depth == 0)
        close = i;
      else if (rest[i] == ',' && depth == 1 && comma == std::string_view::npos)
        comma = i;
    }
    if (kw == "acsol" && comma == std::string_view::npos) comma = close;
    if (close == std::string_view::npos || comma == std::string_view::npos || comma > close)
      return fail("`" + std::string(kw) + "`: expected `(row,col)`");
    a.row = std::string(trim(rest.substr(1, comma - 1)));
    if (comma < close) a.col = std::string(trim(rest.substr(comma + 1, close - comma - 1)));
    a.head = std::string(rest.substr(0, close + 1));
    bool f = false, re = false, im = false;
    std::string_view tail = trim(rest.substr(close + 1));
    while (!tail.empty()) {
      size_t sp = tail.find_first_of(" \t");
      std::string_view item = tail.substr(0, sp);
      tail = sp == std::string_view::npos ? std::string_view() : trim(tail.substr(sp));
      size_t eq = item.find('=');
      if (eq == std::string_view::npos)
        return fail("`" + std::string(kw) + "`: expected KEY=VALUE, found `" + std::string(item) + "`");
      std::string_view key = item.substr(0, eq), value = item.substr(eq + 1);
      if (key == "name") {
        a.name = std::string(value);
        continue;
      }
      double v;
      if (!parseTbNumber(value, v))
        return fail("`" + std::string(kw) + "`: `" + std::string(value) + "` is not a number");
      if (key == "f")
        a.f = v, f = true, a.fText = std::string(value);
      else if (key == "re")
        a.re = v, re = true;
      else if (key == "im")
        a.im = v, im = true;
      else if (key == "tol")
        a.tol = v, a.tolGiven = true;
      else if (key == "mag")
        a.mag = v;
      else if (key == "phase")
        a.phase = v;
      else
        return fail("`" + std::string(kw) + "`: unknown key `" + std::string(key) + "`");
    }
    if (kw != "acstim") {
      if (!f || !re || !im) return fail("`" + std::string(kw) + "`: expected f=, re= and im=");
      (kw == "acdyn" ? tb.acdyn : tb.acsol).push_back(std::move(a));
    } else {
      tb.acstim.push_back(std::move(a));
    }
    return true;
  }

  bool abstol() {
    if (rest.empty()) return fail("`abstol`: expected NAME = value");
    for (std::string_view item : splitTopLevel(rest)) {
      size_t eq = item.rfind('=');
      if (eq == std::string_view::npos) return fail("`abstol`: expected NAME = value");
      std::string name(trim(item.substr(0, eq)));
      double v;
      if (name.empty() || !parseTbNumber(item.substr(eq + 1), v))
        return fail("`abstol " + name + "`: `" + std::string(trim(item.substr(eq + 1))) + "` is not a number");
      tb.abstols.emplace_back(std::move(name), v);
    }
    return true;
  }

  bool limit() {
    size_t arrow = rest.find("->");
    if (arrow == std::string_view::npos)
      return fail("`limit`: expected [UNKNOWN = value, ...] -> [UNKNOWN = value, ...][, converged = 0 or 1]");
    Testbench::Limit l;
    for (bool after : {false, true})
      for (std::string_view item : splitTopLevel(after ? rest.substr(arrow + 2) : rest.substr(0, arrow))) {
        if (item.empty()) continue;
        size_t eq = item.find('=');
        double v;
        if (eq == std::string_view::npos || !parseTbNumber(item.substr(eq + 1), v))
          return fail("`limit`: expected UNKNOWN = value, found `" + std::string(item) + "`");
        if (after && trim(item.substr(0, eq)) == "converged") {
          if (v != 0.0 && v != 1.0) return fail("`limit`: `converged` is 0 or 1");
          l.converged = static_cast<int>(v);
          continue;
        }
        TbBinding b;
        b.line = lineNo;
        if (!parseUnknown(item.substr(0, eq), b.unknown, why)) return fail("`limit`: " + why);
        b.values.push_back(v);
        (after ? l.want : l.old).push_back(std::move(b));
      }
    tb.limits.push_back(std::move(l));
    return true;
  }

  bool seed() {
    for (std::string_view item : splitTopLevel(rest)) {
      const size_t eq = item.find('=');
      double v;
      if (eq == std::string_view::npos || !parseTbNumber(item.substr(eq + 1), v))
        return fail("`seed`: expected UNKNOWN = value, found `" + std::string(item) + "`");
      TbBinding b;
      b.line = lineNo;
      if (!parseUnknown(item.substr(0, eq), b.unknown, why)) return fail("`seed`: " + why);
      b.values.push_back(v);
      tb.seeds.push_back(std::move(b));
    }
    return true;
  }

  bool disciplineResolution() {
    // LRM 7.4.4's mode, read by connect-module insertion (src/mixed/connect.cpp). A design
    // the analog runner runs has no discrete half, and for continuous disciplines both
    // algorithms resolve alike (7.4.5).
    if (rest != "basic" && rest != "detail") return fail("`discipline-resolution`: expected `basic` or `detail`");
    return true;
  }

  bool display() {
    // `record`: the display tasks of the accepted point reach the transcript through the
    // host (VerA 0.23's record channel). The reference runner's device already shows only the
    // accepted point's output, and $debug's per iteration (LRM 9.4.6): nothing changes.
    if (rest != "record") return fail("`display`: expected `record`");
    return true;
  }

  bool meta() {
    tb.metaNamed = true;
    if (rest != "none") tb.meta.emplace_back(rest);
    return true;
  }

  bool noise() {
    tb.noise.push_back(TbNoise{std::string(trim(rest)), lineNo});
    return true;
  }

  bool breakpoints() {
    // every run stops at the breakpoints of its device: nothing to turn on
    return true;
  }

  bool tolerance() {
    if (!parseTolerance(rest, tb.step, why)) return fail("`tolerance`: " + why);
    return true;
  }

  bool solve() {
    if (!rest.empty()) return fail("`solve` takes no operands");
    tb.solve = true;
    return true;
  }

  bool time() {
    if (!parseList(rest, tb.times, why)) return fail("`time`: " + why);
    for (size_t i = 0; i < tb.times.size(); ++i)
      if (!std::isfinite(tb.times[i]) || tb.times[i] < 0 || (i > 0 && tb.times[i] <= tb.times[i - 1]))
        return fail("`time`: the grid must be finite, not negative and strictly increasing");
    return true;
  }

  bool temperature() {
    if (!parseTbNumber(rest, tb.temperature)) return fail("`temp`: `" + std::string(rest) + "` is not a number");
    return true;
  }

  bool analysis() {
    size_t s2 = rest.find_first_of(" \t");
    std::string_view kind = rest.substr(0, s2);
    static constexpr std::pair<std::string_view, AnalysisKind> kKinds[] = {
        {"static", AnalysisKind::Static}, {"ic", AnalysisKind::Ic},     {"nodeset", AnalysisKind::Nodeset},
        {"dc", AnalysisKind::Dc},         {"tran", AnalysisKind::Tran}, {"ac", AnalysisKind::Ac},
        {"noise", AnalysisKind::Noise}};
    bool found = false;
    for (const auto& k : kKinds)
      if (k.first == kind) {
        tb.analysis = k.second;
        found = true;
      }
    if (!found)
      return fail("`analysis`: unknown kind `" + std::string(kind) + "` (static, ic, nodeset, dc, tran, ac, noise)");
    tb.analysisSet = true;
    tb.analysisName = s2 == std::string_view::npos ? std::string() : std::string(trim(rest.substr(s2)));
    return true;
  }

  bool plusargs() {
    for (std::string_view word : splitTopLevel(rest, ' '))
      if (!word.empty()) tb.plusargs.emplace_back(word);
    return true;
  }

  bool print() {
    if (rest == "none")
      tb.print = TbPrint::None;
    else if (rest == "residual")
      tb.print = TbPrint::Residual;
    else
      return fail("`print`: expected `none` or `residual`");
    return true;
  }

  struct Directive {
    std::string_view name;
    bool (DirectiveReader::*read)();
  };
  static constexpr Directive kDirectives[] = {
      {"param", &DirectiveReader::param},
      {"psweep", &DirectiveReader::psweep},
      {"bias", &DirectiveReader::bias},
      {"sweep", &DirectiveReader::sweep},
      {"wave", &DirectiveReader::sweep},
      {"frequencies", &DirectiveReader::frequencies},
      {"acsweep", &DirectiveReader::acSweep},
      {"noisesol", &DirectiveReader::noiseSolution},
      {"acdyn", &DirectiveReader::acRow},
      {"acstim", &DirectiveReader::acRow},
      {"acsol", &DirectiveReader::acRow},
      {"abstol", &DirectiveReader::abstol},
      {"seed", &DirectiveReader::seed},
      {"limit", &DirectiveReader::limit},
      {"discipline-resolution", &DirectiveReader::disciplineResolution},
      {"display", &DirectiveReader::display},
      {"meta", &DirectiveReader::meta},
      {"noise", &DirectiveReader::noise},
      {"breakpoints", &DirectiveReader::breakpoints},
      {"tolerance", &DirectiveReader::tolerance},
      {"solve", &DirectiveReader::solve},
      {"time", &DirectiveReader::time},
      {"temp", &DirectiveReader::temperature},
      {"analysis", &DirectiveReader::analysis},
      {"plusargs", &DirectiveReader::plusargs},
      {"print", &DirectiveReader::print},
  };
};

bool DirectiveReader::read(std::string_view keyword, std::string_view operands, uint32_t line) {
  kw = keyword, rest = operands, lineNo = line;
  if (const auto* d = std::ranges::find(kDirectives, kw, &Directive::name); d != std::end(kDirectives))
    return (this->*d->read)();
  if (!notImplemented(kw)) return fail("unknown directive `//! " + std::string(kw) + "`");
  tb.unsupported.emplace_back(kw);
  return true;
}

bool DirectiveReader::finish() {
  for (const TbAcRow& a : tb.acsol)
    if (std::ranges::find(tb.frequencies, a.f) == tb.frequencies.end()) tb.frequencies.push_back(a.f);
  if (!tb.acsol.empty() && !(tb.analysisSet && tb.analysis == AnalysisKind::Ac && tb.solve))
    return fail("`acsol` needs `analysis ac` and `solve`");
  for (const TbNoiseSol& s : tb.noiseSols)
    if (!std::isnan(s.f) && std::ranges::find(tb.frequencies, s.f) == tb.frequencies.end())
      tb.frequencies.push_back(s.f);
  if (!tb.noiseSols.empty()) {
    if (!(tb.analysisSet && tb.analysis == AnalysisKind::Noise && tb.solve) || tb.frequencies.empty())
      return fail("`noisesol` needs `analysis noise`, `solve` and frequencies");
    std::ranges::sort(tb.frequencies);
  }
  return true;
}

}  // namespace

std::expected<Testbench, TbError> parseTestbench(std::string_view source) {
  Testbench tb;
  uint32_t lineNo = 0;
  DirectiveReader reader(tb);
  for (size_t at = 0; at <= source.size();) {
    size_t nl = source.find('\n', at);
    std::string_view line = trim(source.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at));
    at = nl == std::string_view::npos ? source.size() + 1 : nl + 1;
    ++lineNo;
    if (!line.starts_with("//!")) continue;
    line = trim(line.substr(3));
    if (line.empty()) continue;
    size_t sp = line.find_first_of(" \t");
    std::string_view kw = line.substr(0, sp),
                     rest = sp == std::string_view::npos ? std::string_view() : trim(line.substr(sp));
    if (harnessOnly(kw)) continue;
    // the netlist the source is compiled against: read by the compiler (src/hier/spice.cpp)
    if (kw == "spice") continue;
    tb.any = true;
    if (!reader.read(kw, rest, lineNo)) return std::unexpected(TbError{lineNo, reader.error});
  }
  if (!reader.finish()) return std::unexpected(TbError{lineNo, reader.error});
  return tb;
}

// `//! abstol` (LRM 3.6.1.2, 4.5.3) and `//! meta` (2.9.2): what the device publishes, one
// verdict line each (VerA 0.23's testbench form).
bool publishedChecks(const Device& device, const Testbench& tb, std::string& out, std::string& why) {
  char buf[160];
  for (const auto& [name, want] : tb.abstols) {
    double got = 0.0;
    if (!device.abstolOf(name, got) || std::isnan(got)) {
      std::snprintf(buf, sizeof buf, " got=none want=%g ok=0\n", want);
      out += "abstol[" + name + "]" + buf;
      continue;
    }
    bool ok = std::fabs(got - want) <= 1e-9 * std::max(std::fabs(want), std::fabs(got));
    std::snprintf(buf, sizeof buf, " got=%g want=%g ok=%d\n", printable(got), want, ok ? 1 : 0);
    out += "abstol[" + name + "]" + buf;
  }
  if (tb.metaNamed) {
    std::vector<DeclMeta> rows;
    if (!device.declMeta(rows, why)) {
      why += " (`//! meta`)";
      return false;
    }
    out += "meta count got=" + std::to_string(rows.size()) + " want=" + std::to_string(tb.meta.size()) +
           " ok=" + (rows.size() == tb.meta.size() ? "1" : "0") + "\n";
    for (size_t i = 0; i < rows.size(); ++i) {
      std::string got = rows[i].kind + " " + rows[i].name;
      if (rows[i].hasDesc) got += " desc=\"" + rows[i].desc + "\"";
      if (rows[i].hasUnits) got += " units=\"" + rows[i].units + "\"";
      const std::string want = i < tb.meta.size() ? tb.meta[i] : std::string("<none>");
      out += "meta[" + std::to_string(i) + "] got=" + got + " want=" + want + " ok=" + (got == want ? "1" : "0") + "\n";
    }
  }
  return true;
}

// `//! param NAME__ = v` (VerA 0.23's testbench form): the simulator option NAME of LRM 9.15's
// table 9-27, as `$simparam("NAME")` reads it, not a parameter of the module.
std::vector<SimParam> publishedSimParams(double timeUnit, double timePrecision, const std::string& module) {
  std::vector<SimParam> table;
  for (const PublishedSimParam& p : kPublishedSimParams) {
    SimParam sp;
    sp.name = std::string(p.name);
    switch (p.kind) {
      case PublishedSimParam::Number: sp.value = p.value; break;
      case PublishedSimParam::TimeUnit: sp.value = timeUnit; break;
      case PublishedSimParam::TimePrecision: sp.value = timePrecision; break;
      case PublishedSimParam::Cwd: sp.isString = true, sp.text = std::filesystem::current_path().string(); break;
      case PublishedSimParam::ModuleName: sp.isString = true, sp.text = module; break;
    }
    table.push_back(std::move(sp));
  }
  return table;
}

void applySimParamOverrides(const Testbench& tb, std::vector<SimParam>& table) {
  if (tb.step.on)
    for (SimParam& sp : table)
      if (sp.name == "reltol") sp.value = tb.step.reltol;
  for (const TbParam& p : tb.params) {
    if (p.name.size() <= 2 || !p.name.ends_with("__") || p.values.empty()) continue;
    std::string name = p.name.substr(0, p.name.size() - 2);
    bool found = false;
    for (SimParam& sp : table)
      if (sp.name == name && !sp.isString) sp.value = p.values[0], found = true;
    if (!found) {
      SimParam sp;
      sp.name = name;
      sp.value = p.values[0];
      table.push_back(std::move(sp));
    }
  }
}

}  // namespace vams
