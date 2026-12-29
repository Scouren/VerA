// The noise of a device around its operating point: `//! noisesol` (a noise analysis of the circuit) and `//! noise`
// (claims about the generators) of vams/sim/small_signal.h.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "vams/sim/linear_solve.h"
#include "vams/sim/small_signal.h"

namespace vams {

namespace {

std::vector<std::string_view> splitList(std::string_view t) {
  std::vector<std::string_view> parts;
  while (!t.empty()) {
    size_t c = t.find(',');
    parts.push_back(t.substr(0, c));
    if (c == std::string_view::npos) break;
    t.remove_prefix(c + 1);
  }
  return parts;
}
// The density of a generator at frequency f: a table interpolated (held at its ends), else
// white + flicker / f^ef.
double density(const NoiseGen& g, double f) {
  if (g.kind != "table") return g.white + (g.flicker != 0.0 && f > 0.0 ? g.flicker / std::pow(f, g.ef) : 0.0);
  const auto& pts = g.points;
  if (pts.empty()) return 0.0;
  if (f <= pts.front().first) return pts.front().second;
  if (f >= pts.back().first) return pts.back().second;
  size_t k = 1;
  while (k < pts.size() && pts[k].first < f) ++k;
  auto [f0, p0] = pts[k - 1];
  auto [f1, p1] = pts[k];
  if (g.logTable && f0 > 0 && p0 > 0 && p1 > 0)
    return std::exp(std::log(p0) +
                    (std::log(p1) - std::log(p0)) * (std::log(f) - std::log(f0)) / (std::log(f1) - std::log(f0)));
  return p0 + (p1 - p0) * (f - f0) / (f1 - f0);
}

// A name as VerA exports it with a generator (vams/ir/noise.h).
std::string exported(const std::string& name) {
  std::string s;
  char hex[4];
  for (char c : name)
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_')
      s += c;
    else
      std::snprintf(hex, sizeof hex, "Z%02x", static_cast<unsigned>(static_cast<unsigned char>(c))), s += hex;
  return s;
}

// Where a generator is: between two nodes, or (row == col) in the equation of a potential source's flow.
struct Place {
  static constexpr size_t kGround = SIZE_MAX;
  size_t row = kGround, col = kGround;
  double sign = 1.0;  // -1: the branch's flow unknown counts the other way

  // The transfer from it to an output, of which `v` has those from every equation. A flow leaves its row's node for its
  // column's; a potential is subtracted in its branch's equation.
  double of(const std::vector<double>& v) const {
    if (row == col && row != kGround) return -sign * v[row];
    return (row != kGround ? v[row] : 0.0) - (col != kGround ? v[col] : 0.0);
  }
};

// The integral of a density between two frequencies at which it is known: a power law through both, if there is one.
double integral(double f0, double s0, double f1, double s1) {
  if (!(f0 > 0.0 && s0 > 0.0 && s1 > 0.0)) return 0.5 * (s0 + s1) * (f1 - f0);
  const double span = std::log(f1 / f0), exponent = std::log(s1 / s0) / span, c = (exponent + 1.0) * span;
  return s0 * f0 * span * (std::fabs(c) < 1e-8 ? 1.0 : std::expm1(c) / c);
}

// "V(p)" names the net p.
std::string netOf(const std::string& name) {
  return name.starts_with("V(") ? name.substr(2, name.size() - 3) : name;
}

DevicePoint pointOf(const std::vector<double>& x, const Testbench& tb, double time, AnalysisKind analysis) {
  DevicePoint p;
  p.x = x;
  p.temperature = tb.temperature;
  p.abstime = time;
  p.analysis = analysis;
  p.analysisName = tb.analysisName;
  p.iteration = 1;
  return p;
}

// Every generator's place among the unknowns; false: `missing` names what is no unknown.
bool placesOf(const std::vector<NoiseGen>& gens, std::span<const DeviceUnknown> unknowns, std::vector<Place>& places,
              std::string& missing) {
  struct Unknown {
    size_t index;
    double sign;
  };
  std::unordered_map<std::string, Unknown> byName;  // the first of a name counts
  auto flow = [](const std::string& from, const std::string& into) {
    return exported("flow(" + (from.empty() ? "gnd" : from) + (into.empty() ? "" : "," + into) + ")");
  };
  for (size_t k = 0; k < unknowns.size(); ++k) {
    const DeviceUnknown& u = unknowns[k];
    if (u.kind == DeviceUnknown::Potential) {
      byName.try_emplace(exported(u.pos), Unknown{k, 1.0});
    } else {
      byName.try_emplace(flow(u.pos, u.neg), Unknown{k, 1.0});
      byName.try_emplace(flow(u.neg, u.pos), Unknown{k, -1.0});
    }
  }
  places.assign(gens.size(), Place{});
  for (size_t g = 0; g < gens.size(); ++g)
    for (auto [name, to] : {std::pair(&gens[g].row, &places[g].row), std::pair(&gens[g].col, &places[g].col)}) {
      const auto at = byName.find(*name);
      if (at != byName.end()) {
        *to = at->second.index;
        if (at->second.sign < 0.0) places[g].sign = -1.0;
      } else if (*name != "gnd") {
        return missing = *name, false;
      }
    }
  return true;
}

}  // namespace

// One `noisesol` run: the generators, and per directive what the frequencies so far have added up to.
struct SmallSignal::NoiseRun {
  const std::vector<NoiseGen>& gens;
  const std::vector<Place>& places;
  std::vector<double> jac, re, im;  // the admittance; the transfers from every equation to the output
  std::vector<double> total, before;
};

// The generators of one source add as amplitudes, with their signs, and sources as powers. Returns the density at the
// output; `lines`: the part of each source.
double SmallSignal::noiseDensity(const NoiseRun& run, double f, std::string& lines) const {
  struct Source {
    double re = 0.0, im = 0.0, power = 0.0;  // power: of the source itself
    const NoiseGen* gen = nullptr;
  };
  std::vector<Source> sources;
  for (size_t g = 0; g < run.gens.size(); ++g) {
    const NoiseGen& gen = run.gens[g];
    if (gen.coeff == 0.0) continue;
    if (gen.source >= sources.size()) sources.resize(gen.source + 1);
    Source& s = sources[gen.source];
    s.gen = &gen;
    s.power = density(gen, f) / (gen.coeff * gen.coeff);
    s.re += gen.coeff * run.places[g].of(run.re), s.im += gen.coeff * run.places[g].of(run.im);
  }
  double sum = 0.0;
  for (const Source& s : sources) {
    if (!s.gen) continue;
    const double part = (s.re * s.re + s.im * s.im) * s.power;
    sum += part;
    if (tb.print == TbPrint::Residual)
      lines += "    " + s.gen->kind + "#" + std::to_string(s.gen->source) +
               (s.gen->name.empty() ? "" : " " + s.gen->name) + " = " + sci(part) + "\n";
  }
  return sum;
}

// |gain|^2 from the unknown `u` to the output: a held one moves its column of Y, a free one's equation gets a unit.
double SmallSignal::noiseGain(const NoiseRun& run, const std::vector<size_t>& freeIdx, size_t u) const {
  const size_t W = x.size() + 1;
  double re = run.re[u], im = run.im[u];
  if (held[u])
    for (size_t i : freeIdx) {
      const double yr = run.jac[i * 2 * W + u], yi = run.jac[i * 2 * W + W + u];
      re -= run.re[i] * yr - run.im[i] * yi, im -= run.re[i] * yi + run.im[i] * yr;
    }
  return re * re + im * im;
}

void SmallSignal::noiseVerdict(const TbNoiseSol& s, const std::string& what, double got, double want) {
  if (std::isnan(want)) return;
  const bool ok = std::fabs(got - want) <= (want == 0.0 ? 1e-26 : s.rtol * std::fabs(want));
  out += "noisesol " + s.head + " " + what + " got=" + formatShortest(got) + " want=" + formatShortest(want) +
         " ok=" + (ok ? "1" : "0") + "\n";
}

// The noise at an output: every generator of the device through its transfer to the output, which one solution of the
// transposed system gives for all of them.
bool SmallSignal::noiseSweep(double time) {
  const size_t N = x.size();
  const std::vector<size_t> freeIdx = freeUnknowns();
  const size_t n = freeIdx.size();
  std::vector<NoiseGen> gens;
  std::vector<Place> places;
  std::string why;
  if (!device.noise(pointOf(x, tb, time, AnalysisKind::Noise), gens, why))
    return status = runUnsupported(err, why + " of module `" + module + "` (`//! noisesol`)"), false;
  if (!placesOf(gens, unknowns, places, why))
    return status = runUnsupported(err, "the noise generator on `" + why + "` of module `" + module + "`"), false;

  std::vector<uint32_t> all(2 * n);  // of the real system of twice the size
  std::iota(all.begin(), all.end(), 0u);
  LinearSolver solver;
  solver.select(all, 2 * n);
  const std::vector<double> zeros(tb.noiseSols.size(), 0.0);
  NoiseRun run{gens, places, {}, std::vector<double>(N), std::vector<double>(N), zeros, zeros};
  std::vector<double> a, z(2 * n);
  auto unknownOf = [&](const TbNoiseSol& s, const std::string& of, const std::string& name, size_t& u) {
    if (index(netOf(name), u)) return true;
    status = usage("line " + std::to_string(s.line) + ": `noisesol" + of + "`: module `" + module +
                   "` has no unknown `" + name + "`");
    return false;
  };
  double fBefore = NAN;
  for (double f : tb.frequencies) {
    if (f == fBefore) continue;
    for (const NoiseGen& g : gens)
      if (f == 0.0 && g.flicker != 0.0 && g.ef > 0.0) {
        out += "error: the noise of source `" + (g.name.empty() ? std::to_string(g.source) : g.name) +
               "` (flicker) has no density at 0 Hz\n";
        status = kRunFailed;
        return false;
      }
    if (!smallSignalEval(time, f, 1, run.jac, AnalysisKind::Noise)) return false;
    assemble(run.jac, freeIdx, N, true, a);
    const MatrixScan scan = scanMatrix(a);
    if (tb.print == TbPrint::Residual) out += "--- noise f = " + formatShortest(f) + " ---\n";
    for (size_t k = 0; k < tb.noiseSols.size(); ++k) {
      const TbNoiseSol& s = tb.noiseSols[k];
      size_t u;
      std::ranges::fill(z, 0.0);
      for (const std::string* name : {&s.p, &s.n}) {
        if (name->empty()) continue;
        if (!unknownOf(s, " " + s.head, *name, u)) return false;
        if (auto it = std::ranges::find(freeIdx, u); it != freeIdx.end())  // (a held one has no noise)
          z[static_cast<size_t>(it - freeIdx.begin())] += name == &s.p ? 1.0 : -1.0;
      }
      solver.solve(a, scan, z);
      std::ranges::fill(run.re, 0.0), std::ranges::fill(run.im, 0.0);
      for (size_t j = 0; j < n; ++j) run.re[freeIdx[j]] = z[j], run.im[freeIdx[j]] = z[n + j];

      std::string lines;
      const double psd = noiseDensity(run, f, lines);
      double referred = NAN;
      if (!s.input.empty()) {
        if (!unknownOf(s, "", s.input, u)) return false;
        referred = psd / noiseGain(run, freeIdx, u);
      }
      if (tb.print == TbPrint::Residual) {
        out += "  " + s.head + " = " + sci(psd) + "\n";
        if (!s.input.empty()) out += "  " + s.input + " = " + sci(referred) + "\n";
        out += lines;
      }
      if (s.f == f) {
        noiseVerdict(s, "f=" + s.fText + " psd", psd, s.psd);
        noiseVerdict(s, "f=" + s.fText + " inpsd", referred, s.inpsd);
      }
      if (!std::isnan(fBefore)) run.total[k] += integral(fBefore, run.before[k], f, psd);
      run.before[k] = psd;
    }
    fBefore = f;
  }
  for (size_t k = 0; k < tb.noiseSols.size(); ++k) {
    const TbNoiseSol& s = tb.noiseSols[k];
    if (tb.print == TbPrint::Residual) out += "noise total " + s.head + " = " + sci(std::sqrt(run.total[k])) + "\n";
    noiseVerdict(s, "total", std::sqrt(run.total[k]), s.total);
  }
  return true;
}

// ---- `//! noise`: VerA's export claims -------------------------------------------------------------------------------
namespace {

std::string_view trimmed(std::string_view t) {
  while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
  while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r')) t.remove_suffix(1);
  return t;
}

// `f:v,f:v,...`
bool parsePairs(std::string_view text, std::vector<std::pair<double, double>>& pairs) {
  bool parsed = true;
  for (std::string_view item : splitList(text)) {
    const size_t colon = item.find(':');
    double f = 0.0, v = 0.0;
    parsed = parsed && colon != std::string_view::npos && parseTbNumber(item.substr(0, colon), f) &&
             parseTbNumber(item.substr(colon + 1), v);
    pairs.emplace_back(f, v);
  }
  return parsed;
}

// What one claim says of a generator: `kind(row,col)#source`, then attributes KEY=VALUE.
struct Claim {
  std::string head;
  std::vector<std::pair<std::string, std::string>> attributes;
  double rtol = 1e-9;

  std::string parse(std::string_view text) {  // what is wrong with it, or nothing
    const size_t blank = text.find_first_of(" \t");
    head = std::string(text.substr(0, blank));
    std::string_view rest = blank == std::string_view::npos ? std::string_view() : trimmed(text.substr(blank));
    while (!rest.empty()) {
      const size_t end = std::min(rest.find_first_of(" \t"), rest.size()), eq = rest.substr(0, end).find('=');
      const std::string word(rest.substr(0, end));
      rest = trimmed(rest.substr(end));
      if (eq == std::string_view::npos) return "`" + word + "` is not key=value";
      if (word.starts_with("rtol=")) {
        if (!parseTbNumber(word.substr(eq + 1), rtol)) return "bad rtol";
      } else {
        attributes.emplace_back(word.substr(0, eq), word.substr(eq + 1));
      }
    }
    return {};
  }
  bool close(double a, double b) const { return a == b || std::fabs(a - b) <= rtol * std::max(std::fabs(b), 1e-300); }
};

struct Answer {
  std::string got;
  bool ok = false;
};

// `points=`: the table's points; `psd=`: the density at each frequency.
Answer checkPairs(const Claim& claim, const NoiseGen& g, bool points, const std::string& value) {
  std::vector<std::pair<double, double>> want, got;
  Answer a;
  a.ok = parsePairs(value, want);
  if (points)
    got = g.points;
  else
    for (const auto& [f, v] : want) got.emplace_back(f, density(g, f));
  a.ok = a.ok && got.size() == want.size();
  for (size_t k = 0; k < got.size(); ++k) {
    a.got += (k ? "," : "") + formatShortest(got[k].first) + ":" + formatShortest(got[k].second);
    a.ok = a.ok && claim.close(got[k].first, want[k].first) && claim.close(got[k].second, want[k].second);
  }
  return a;
}

// Generators of one source are correlated, by the sign of their product; those of two are not.
double correlation(const std::vector<NoiseGen>& gens, size_t i, size_t j) {
  if (i >= gens.size() || j >= gens.size()) return NAN;
  if (gens[i].source != gens[j].source) return 0.0;
  return gens[i].coeff * gens[j].coeff < 0 ? -1.0 : 1.0;
}

}  // namespace

// The generators the device has at the accepted point: one `ok=` line for their count, then per claim one for its
// topology and one per attribute (name, white, flicker, ef, interp, points, psd, each corr=k:v).
bool SmallSignal::noiseChecks(double time) {
  if (tb.noise.empty()) return true;
  DevicePoint p = pointOf(x, tb, time, tb.analysisSet ? tb.analysis : AnalysisKind::Dc);
  p.tangents = true;
  std::vector<NoiseGen> gens;
  std::string why;
  if (!device.noise(p, gens, why))
    return status = runUnsupported(err, why + " of module `" + module + "` (`//! noise`)"), false;
  std::vector<const TbNoise*> claims;
  for (const TbNoise& n : tb.noise)
    if (n.text != "none") claims.push_back(&n);
  auto line = [&](const std::string& what, const std::string& got, const std::string& want, bool ok) {
    out += "noise " + what + " got=" + got + " want=" + want + " ok=" + (ok ? "1" : "0") + "\n";
  };
  line("generators", std::to_string(gens.size()), std::to_string(claims.size()), gens.size() == claims.size());
  for (size_t i = 0; i < claims.size(); ++i) {
    const std::string tag = "[" + std::to_string(i) + "]";
    Claim claim;
    const std::string wrong = claim.parse(claims[i]->text);
    const NoiseGen* g = i < gens.size() ? &gens[i] : nullptr;
    const std::string got = g ? g->kind + "(" + g->row + "," + g->col + ")#" + std::to_string(g->source) : "none";
    line(tag, got, claim.head, got == claim.head);
    if (!wrong.empty()) return status = usage("line " + std::to_string(claims[i]->line) + ": `noise`: " + wrong), false;
    for (const auto& [key, value] : claim.attributes) {
      if (key == "name") {
        line(tag + " name", g ? g->name : "", value, g && g->name == value);
      } else if (key == "corr") {
        const size_t colon = value.find(':');
        const std::string other = value.substr(0, colon);
        double want = 0.0;
        const bool parsed = colon != std::string::npos && parseTbNumber(value.substr(colon + 1), want);
        const double c = parsed ? correlation(gens, i, std::strtoul(other.c_str(), nullptr, 10)) : NAN;
        line(tag + " corr " + other, formatShortest(c), parsed ? formatShortest(want) : value,
             parsed && claim.close(c, want));
      } else if (key == "interp") {
        const std::string interp = !g ? "" : g->kind != "table" ? "none" : g->logTable ? "log" : "linear";
        line(tag + " interp", interp, value, interp == value);
      } else if (key == "points" || key == "psd") {
        const Answer a = g ? checkPairs(claim, *g, key == "points", value) : Answer{};
        line(tag + " " + key, a.got, value, a.ok);
      } else if (key == "white" || key == "flicker" || key == "ef") {
        double want = 0.0;
        const bool parsed = parseTbNumber(value, want);
        const double number = !g ? NAN : key == "white" ? g->white : key == "flicker" ? g->flicker : g->ef;
        line(tag + " " + key, formatShortest(number), value, parsed && g && claim.close(number, want));
      } else {
        return status = runUnsupported(err, "`//! noise` attribute `" + key + "`"), false;
      }
    }
  }
  return true;
}

}  // namespace vams
