// Small-signal and noise directives (sim/small_signal.h).
#include "vams/sim/small_signal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>

#include "vams/sim/linear_solve.h"

namespace vams {

namespace {

std::string sci(double v) {
  if (std::isnan(v)) return "nan";
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.6e", v);
  std::string s(buf);
  size_t e = s.find('e');
  if (e == std::string::npos) return s;
  std::string mantissa = s.substr(0, e);
  int exponent = std::atoi(s.c_str() + e + 1);
  return mantissa + "e" + std::to_string(exponent);
}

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
  if (g.logTable && f0 > 0 && p0 > 0 && p1 > 0) return std::exp(std::log(p0) + (std::log(p1) - std::log(p0)) * (std::log(f) - std::log(f0)) / (std::log(f1) - std::log(f0)));
  return p0 + (p1 - p0) * (f - f0) / (f1 - f0);
}

}  // namespace

int SmallSignal::usage(const std::string& what) {
  err += "vamsc: --run: " + what + "\n";
  return kRunUsage;
}

// ---- small signal -------------------------------------------------------------------------------
// The device's small-signal admittance at the accepted point x (DevicePoint::smallSignal):
// n rows of 2 (n + 1) columns, real parts then imaginary parts, column n the stimulus.
bool SmallSignal::smallSignalEval(double time, double f, uint8_t mode, std::vector<double>& jac) {
  DevicePoint p;
  p.x = x;
  p.temperature = tb.temperature;
  p.abstime = time;
  p.analysis = AnalysisKind::Ac;
  p.analysisName = tb.analysisName;
  p.tangents = true;
  p.smallSignal = mode;
  p.freq = f;
  p.iteration = 1;
  DeviceResult r;
  device.eval(p, r);
  if (!r.failure.empty()) {
    out += "error: " + r.failure + "\n";
    status = kRunFailed;
    return false;
  }
  if (r.jacobian.size() != x.size() * 2 * (x.size() + 1)) {
    status = runUnsupported(err, "a small-signal evaluation of module `" + module + "`");
    return false;
  }
  jac = std::move(r.jacobian);
  return true;
}

// An ac analysis at each `//! frequencies` value around the accepted operating point: the
// free unknowns solve Y(j w) X = -stimulus (a held unknown is a source without ac part).
bool SmallSignal::acSweep(double time) {
  const size_t N = x.size(), W = N + 1;
  std::vector<size_t> freeIdx;
  for (size_t i = 0; i < N && tb.solve; ++i)
    if (!held[i]) freeIdx.push_back(i);
  const size_t n = freeIdx.size();
  std::vector<uint32_t> all(2 * n);   // of the real system of twice the size
  std::iota(all.begin(), all.end(), 0u);
  LinearSolver solver;
  solver.select(all, 2 * n);
  for (double f : tb.frequencies) {
    std::vector<double> jac;
    if (!smallSignalEval(time, f, 1, jac)) return false;
    std::vector<double> a(4 * n * n, 0.0), b(2 * n, 0.0);
    for (size_t i = 0; i < n; ++i) {
      const double* row = jac.data() + freeIdx[i] * 2 * W;
      for (size_t j = 0; j < n; ++j) {
        double re = row[freeIdx[j]], im = row[W + freeIdx[j]];
        a[i * 2 * n + j] = re;
        a[i * 2 * n + n + j] = -im;
        a[(n + i) * 2 * n + j] = im;
        a[(n + i) * 2 * n + n + j] = re;
      }
      b[i] = -row[N];
      b[n + i] = -row[W + N];
    }
    solver.solve(a, scanMatrix(a), b);
    std::vector<double> re(N, 0.0), im(N, 0.0);
    for (size_t j = 0; j < n; ++j) re[freeIdx[j]] = b[j], im[freeIdx[j]] = b[n + j];
    if (tb.print == TbPrint::Residual) {
      out += "--- ac f = " + formatShortest(f) + " ---\n";
      for (size_t i = 0; i < N; ++i) out += "  x[" + unknowns[i].name + "] = (" + sci(re[i]) + ", " + sci(im[i]) + ")\n";
    }
    if (options.observer) options.observer->smallSignal(f, re, im);
    for (const TbAcRow& a : tb.acsol) {
      if (a.f != f) continue;
      double got[2] = {0.0, 0.0};
      for (const std::string* name : {&a.row, &a.col}) {
        if (name->empty()) continue;
        size_t k = 0;
        while (k < N && unknowns[k].name != *name && !(unknowns[k].kind == DeviceUnknown::Potential && unknowns[k].pos == *name)) ++k;
        if (k == N) return status = usage("line " + std::to_string(a.line) + ": `acsol " + a.head + "`: module `" + module + "` has no such unknown"), false;
        double sign = name == &a.row ? 1.0 : -1.0;
        got[0] += sign * re[k];
        got[1] += sign * im[k];
      }
      double want[2] = {a.re, a.im};
      double tol = a.tolGiven ? a.tol : 1e-9 * std::max(std::hypot(a.re, a.im), 1e-300);
      for (int part = 0; part < 2; ++part)
        out += "acsol " + a.head + " f=" + a.fText + (part ? " im" : " re") + " got=" + formatShortest(got[part]) + " want=" + formatShortest(want[part]) + " ok=" +
               (std::fabs(got[part] - want[part]) <= tol ? "1" : "0") + "\n";
    }
  }
  return true;
}

// `//! noise` (VerA's export claims): the generators the device has at the accepted point,
// one `ok=` line for their count, then per claim one for its topology `kind(row,col)#source`
// and one per attribute (name, white, flicker, ef, each corr=k:v; rtol= is the tolerance).
// A generator's correlation with another is the sign of their product for one source, else 0.
bool SmallSignal::noiseChecks(double time) {
  if (tb.noise.empty()) return true;
  DevicePoint p;
  p.x = x;
  p.temperature = tb.temperature;
  p.abstime = time;
  p.analysis = tb.analysisSet ? tb.analysis : AnalysisKind::Dc;
  p.analysisName = tb.analysisName;
  p.tangents = true;
  p.iteration = 1;
  auto trim = [](std::string_view t) {
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t' || t.back() == '\r')) t.remove_suffix(1);
    return t;
  };
  std::vector<NoiseGen> gens;
  std::string why;
  if (!device.noise(p, gens, why)) return status = runUnsupported(err, why + " of module `" + module + "` (`//! noise`)"), false;
  std::vector<const TbNoise*> claims;
  for (const TbNoise& n : tb.noise)
    if (n.text != "none") claims.push_back(&n);
  auto line = [&](const std::string& what, const std::string& got, const std::string& want, bool ok) {
    out += "noise " + what + " got=" + got + " want=" + want + " ok=" + (ok ? "1" : "0") + "\n";
  };
  line("generators", std::to_string(gens.size()), std::to_string(claims.size()), gens.size() == claims.size());
  auto corr = [&](size_t i, size_t j) {
    if (i >= gens.size() || j >= gens.size()) return std::nan("");
    if (gens[i].source != gens[j].source) return 0.0;
    return gens[i].coeff * gens[j].coeff < 0 ? -1.0 : 1.0;
  };
  for (size_t i = 0; i < claims.size(); ++i) {
    std::string_view text = claims[i]->text;
    size_t sp = text.find_first_of(" \t");
    std::string head(text.substr(0, sp));
    std::string tag = "[" + std::to_string(i) + "]";
    const NoiseGen* g = i < gens.size() ? &gens[i] : nullptr;
    std::string got = g ? g->kind + "(" + g->row + "," + g->col + ")#" + std::to_string(g->source) : std::string("none");
    line(tag, got, head, got == head);
    double rtol = 1e-9;
    std::vector<std::pair<std::string, std::string>> attrs;
    for (std::string_view rest = sp == std::string_view::npos ? std::string_view() : text.substr(sp); !trim(rest).empty();) {
      rest = trim(rest);
      size_t e = rest.find_first_of(" \t");
      std::string_view word = rest.substr(0, e);
      rest = e == std::string_view::npos ? std::string_view() : rest.substr(e);
      size_t eq = word.find('=');
      if (eq == std::string_view::npos) return status = usage("line " + std::to_string(claims[i]->line) + ": `noise`: `" + std::string(word) + "` is not key=value"), false;
      std::string key(word.substr(0, eq)), value(word.substr(eq + 1));
      if (key == "rtol") {
        if (!parseTbNumber(value, rtol)) return status = usage("line " + std::to_string(claims[i]->line) + ": `noise`: bad rtol"), false;
      } else {
        attrs.emplace_back(key, value);
      }
    }
    auto close = [&](double a, double b) { return a == b || std::fabs(a - b) <= rtol * std::max(std::fabs(b), 1e-300); };
    for (const auto& [key, value] : attrs) {
      if (key == "name") {
        line(tag + " name", g ? g->name : "", value, g && g->name == value);
        continue;
      }
      if (key == "corr") {
        size_t colon = value.find(':');
        double want = 0.0;
        size_t j = 0;
        bool parsed = colon != std::string::npos && parseTbNumber(value.substr(colon + 1), want);
        if (parsed) j = static_cast<size_t>(std::strtoul(value.substr(0, colon).c_str(), nullptr, 10));
        double c = parsed ? corr(i, j) : std::nan("");
        line(tag + " corr " + value.substr(0, colon), formatShortest(c), parsed ? formatShortest(want) : value, parsed && close(c, want));
        continue;
      }
      if (key == "interp") {
        std::string got = !g ? "" : g->kind != "table" ? "none" : g->logTable ? "log" : "linear";
        line(tag + " interp", got, value, got == value);
        continue;
      }
      if (key == "points" || key == "psd") {   // f:v,f:v,...: the table's points, or the density at each f
        std::vector<std::pair<double, double>> want;
        bool parsed = true;
        for (std::string_view item : splitList(value)) {
          size_t colon = item.find(':');
          double f = 0.0, v = 0.0;
          parsed = parsed && colon != std::string_view::npos && parseTbNumber(item.substr(0, colon), f) && parseTbNumber(item.substr(colon + 1), v);
          want.emplace_back(f, v);
        }
        bool good = parsed && g;
        std::string got;
        if (g && key == "points") {
          good = good && g->points.size() == want.size();
          for (size_t k = 0; k < g->points.size(); ++k) {
            got += (k ? "," : "") + formatShortest(g->points[k].first) + ":" + formatShortest(g->points[k].second);
            if (good) good = close(g->points[k].first, want[k].first) && close(g->points[k].second, want[k].second);
          }
        } else if (g) {
          for (size_t k = 0; k < want.size(); ++k) {
            double d = density(*g, want[k].first);
            got += (k ? "," : "") + formatShortest(want[k].first) + ":" + formatShortest(d);
            if (good) good = close(d, want[k].second);
          }
        }
        line(tag + " " + key, got, value, good);
        continue;
      }
      double want = 0.0;
      bool parsed = parseTbNumber(value, want);
      double gotv = !g ? std::nan("") : key == "white" ? g->white : key == "flicker" ? g->flicker : key == "ef" ? g->ef : std::nan("");
      if (!(key == "white" || key == "flicker" || key == "ef")) return status = runUnsupported(err, "`//! noise` attribute `" + key + "`"), false;
      line(tag + " " + key, formatShortest(gotv), value, parsed && g && close(gotv, want));
    }
  }
  return true;
}

// `//! acdyn` and `//! acstim` at the last accepted point: two `ok=` lines per acdyn row
// (real and imaginary part), one per acstim source.
bool SmallSignal::acChecks(double time) {
  if (tb.acdyn.empty() && tb.acstim.empty()) return true;
  const size_t N = x.size(), W = N + 1;
  auto index = [&](const std::string& name, size_t& k) {
    for (k = 0; k < N; ++k)
      if (unknowns[k].name == name || (unknowns[k].kind == DeviceUnknown::Potential && unknowns[k].pos == name)) return true;
    return false;
  };
  auto verdict = [](double got, double want, double tol) { return std::fabs(got - want) <= tol || (got == want); };
  for (const TbAcRow& a : tb.acdyn) {
    size_t row, col;
    if (!index(a.row, row) || !index(a.col, col)) return status = usage("line " + std::to_string(a.line) + ": `acdyn " + a.head + "`: module `" + module + "` has no such unknown"), false;
    std::vector<double> full, flat;
    if (!smallSignalEval(time, a.f, 1, full) || !smallSignalEval(time, a.f, 2, flat)) return false;
    double got[2] = {full[row * 2 * W + col] - flat[row * 2 * W + col], full[row * 2 * W + W + col] - flat[row * 2 * W + W + col]};
    double want[2] = {a.re, a.im};
    for (int part = 0; part < 2; ++part) {
      double tol = a.tolGiven ? a.tol : 1e-9 * std::max(1.0, std::fabs(want[part]));
      out += "acdyn " + a.head + " f=" + a.fText + (part ? " im" : " re") + " got=" + formatShortest(got[part]) + " want=" + formatShortest(want[part]) +
             " ok=" + (verdict(got[part], want[part], tol) ? "1" : "0") + "\n";
    }
  }
  if (!tb.acstim.empty()) {
    std::vector<double> jac;
    if (!smallSignalEval(time, 0.0, 1, jac)) return false;
    std::vector<double> wantRe(N, 0.0), wantIm(N, 0.0);
    std::vector<std::pair<size_t, size_t>> at;
    for (const TbAcRow& a : tb.acstim) {
      size_t row = SIZE_MAX, col = SIZE_MAX;
      if (!index(a.row, row) && !index(a.col, col)) return status = usage("line " + std::to_string(a.line) + ": `acstim " + a.head + "`: module `" + module + "` has no such unknown"), false;
      index(a.col, col);
      double re = a.mag * std::cos(a.phase), im = a.mag * std::sin(a.phase);
      if (row < N) wantRe[row] += re, wantIm[row] += im;
      if (col < N) wantRe[col] -= re, wantIm[col] -= im;
      at.emplace_back(row, col);
    }
    for (size_t k = 0; k < tb.acstim.size(); ++k) {
      bool ok = true;
      for (size_t i : {at[k].first, at[k].second}) {
        if (i >= N) continue;
        double gr = jac[i * 2 * W + N], gi = jac[i * 2 * W + W + N];
        ok = ok && verdict(gr, wantRe[i], 1e-12 * std::max(1.0, std::fabs(wantRe[i]))) && verdict(gi, wantIm[i], 1e-12 * std::max(1.0, std::fabs(wantIm[i])));
      }
      out += "acstim[" + std::to_string(k) + "] got=" + tb.acstim[k].head + " name=" + tb.acstim[k].name + " ok=" + (ok ? "1" : "0") + "\n";
    }
  }
  return true;
}

}  // namespace vams
