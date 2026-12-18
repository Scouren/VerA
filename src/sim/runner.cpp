// The reference runner (see sim/runner.h for what it does). It knows a device only
// through sim/device.h.
#include "vams/sim/runner.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>

namespace vams {
namespace {

// A mantissa with six decimals and a bare exponent: 1.000000e0, -1.000000e-3.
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

// Solves A dx = b for the n unknowns in place (the solution is left in b, indexed by
// column). Each row is first divided by its largest entry; pivoting is partial; a column
// without a usable pivot keeps dx = 0.
void solveDense(std::vector<double>& a, std::vector<double>& b, size_t n) {
  for (size_t r = 0; r < n; ++r) {
    double big = 0.0;
    for (size_t c = 0; c < n; ++c) big = std::max(big, std::fabs(a[r * n + c]));
    if (big == 0.0 || !std::isfinite(big)) continue;
    for (size_t c = 0; c < n; ++c) a[r * n + c] /= big;
    b[r] /= big;
  }
  std::vector<size_t> pivotRow(n, SIZE_MAX);
  size_t row = 0;
  for (size_t col = 0; col < n && row < n; ++col) {
    size_t best = row;
    for (size_t r = row + 1; r < n; ++r)
      if (std::fabs(a[r * n + col]) > std::fabs(a[best * n + col])) best = r;
    double pivot = a[best * n + col];
    if (!(std::fabs(pivot) > 1e-13)) continue;   // no usable pivot: this unknown is not determined
    if (best != row) {
      for (size_t c = 0; c < n; ++c) std::swap(a[row * n + c], a[best * n + c]);
      std::swap(b[row], b[best]);
    }
    for (size_t c = 0; c < n; ++c) a[row * n + c] /= pivot;
    b[row] /= pivot;
    for (size_t r = 0; r < n; ++r) {
      if (r == row) continue;
      double f = a[r * n + col];
      if (f == 0.0) continue;
      for (size_t c = 0; c < n; ++c) a[r * n + c] -= f * a[row * n + c];
      b[r] -= f * b[row];
    }
    pivotRow[col] = row++;
  }
  std::vector<double> dx(n, 0.0);
  for (size_t col = 0; col < n; ++col)
    if (pivotRow[col] != SIZE_MAX) dx[col] = b[pivotRow[col]];
  b = dx;
}

struct Runner {
  Device& device;
  const RunOptions& options;
  const Testbench& tb;
  std::string& out;
  std::string& err;
  Runner(Device& d, const RunOptions& o, const Testbench& t, std::string& outText, std::string& errText) : device(d), options(o), tb(t), out(outText), err(errText) {}

  std::string module;                   // the device's module name
  std::span<const DeviceUnknown> unknowns;
  std::vector<double> x;
  std::vector<uint8_t> fixed;
  int status = kRunOk;
  uint32_t solves = 0;                  // counts points, for `--- point N ---`
  bool stopRun = false;

  int usage(const std::string& what) {
    err += "vamsc: --run: " + what + "\n";
    return kRunUsage;
  }

  // The unknown a directive names: its index and the sign with which the directive's
  // spelling reads it. Returns false with `why` set if the device has no such unknown.
  bool resolve(const TbUnknown& u, size_t& index, double& sign, std::string& why) const {
    sign = 1.0;
    auto hasNet = [&](const std::string& name) {
      for (const DeviceUnknown& k : unknowns)
        if (k.kind == DeviceUnknown::Potential && k.pos == name) return true;
      return false;
    };
    switch (u.kind) {
      case TbUnknown::Potential:
        for (size_t k = 0; k < unknowns.size(); ++k)
          if (unknowns[k].kind == DeviceUnknown::Potential && unknowns[k].pos == u.a) return index = k, true;
        return why = "module `" + module + "` has no net `" + u.a + "`", false;
      case TbUnknown::Flow: {
        std::string a = u.a == "gnd" && !hasNet(u.a) ? std::string() : u.a, b = u.b == "gnd" && !hasNet(u.b) ? std::string() : u.b;   // `gnd`: ground
        if ((!a.empty() && !hasNet(a)) || (!b.empty() && !hasNet(b))) return why = "module `" + module + "` has no net `" + (!a.empty() && !hasNet(a) ? a : b) + "`", false;
        for (size_t k = 0; k < unknowns.size(); ++k) {
          const DeviceUnknown& f = unknowns[k];
          if (f.kind != DeviceUnknown::Flow) continue;
          if (f.pos == a && f.neg == b) return index = k, true;
          if (f.pos == b && f.neg == a) return index = k, sign = -1.0, true;
        }
        return why = "the flow of branch " + u.text + " is not an unknown of module `" + module + "`", false;
      }
      case TbUnknown::PortFlow:
        for (size_t k = 0; k < unknowns.size(); ++k)
          if (unknowns[k].kind == DeviceUnknown::Flow && unknowns[k].pos == "<" + u.a + ">") return index = k, true;
        return why = "port flow " + u.text + " is not an unknown of module `" + module + "`", false;
    }
    return false;
  }

  // ---- the card -----------------------------------------------------------------------------
  // Parameter values: defaults, then `//! param`, then the current psweep values, then --param.
  bool card(const std::vector<std::pair<std::string, double>>& psweep) {
    std::vector<ParamSetting> settings;
    std::vector<std::pair<std::string, std::string>> setNames;   // (parameter, as written)
    auto set = [&](const std::string& name, double v) -> bool {
      for (const DeviceParam& dp : device.params())
        if (dp.name == name) {
          ParamSetting ps;
          ps.name = dp.aliasOf.empty() ? name : dp.aliasOf;   // an alias sets its parameter (LRM 3.4.7)
          ps.value = v;
          for (const auto& [param, written] : setNames)
            if (param == ps.name && written != name) {
              err += "vamsc: --run: parameter `" + ps.name + "` of module `" + module + "` is given twice, as `" + written + "` and as `" + name + "`\n";
              return false;
            }
          setNames.emplace_back(ps.name, name);
          settings.push_back(std::move(ps));
          return true;
        }
      err += "vamsc: --run: module `" + module + "` has no parameter `" + name + "`\n";
      return false;
    };
    for (const TbParam& p : tb.params)
      if (!set(p.name, p.values[0])) return status = kRunUsage, false;
    for (const auto& [name, v] : psweep)
      if (!set(name, v)) return status = kRunUsage, false;
    for (const auto& [name, v] : options.params)
      if (!set(name, v)) return status = kRunUsage, false;
    std::string report;
    if (!device.bind(settings, report)) {
      out += report;
      status = kRunFailed;
      return false;
    }
    return true;
  }

  // ---- one point ------------------------------------------------------------------------------
  struct PointInfo {
    double time = 0.0, dt = 0.0;
    AnalysisKind analysis = AnalysisKind::Dc;
    bool initialStep = false, finalStep = false;
    std::string reportAt;   // "t = 1e-09" or, in a dc sweep, "drive = 1.375"
    int iteration = 0;      // the Newton iteration, from 1 ($simparam("iteration"))
    uint8_t smallSignal = 0;   // DevicePoint::smallSignal
    double freq = 0.0;
  };

  // The simulation parameters of LRM 9.15, table 9-27, as this runner has them. The
  // iteration and the analysis are the point's.
  void publishSimParams() {
    auto number = [](std::string name, double value) {
      SimParam sp;
      sp.name = std::move(name);
      sp.value = value;
      return sp;
    };
    auto text = [](std::string name, std::string value) {
      SimParam sp;
      sp.name = std::move(name);
      sp.isString = true;
      sp.text = std::move(value);
      return sp;
    };
    std::vector<SimParam> table = {number("gdev", 0.0),   number("gmin", 1e-12),  number("imax", 1.0),   number("imelt", 1.0),
                                   number("scale", 1.0),  number("shrink", 0.0),  number("reltol", 1e-3), number("simulatorSubversion", 0.0),
                                   number("simulatorVersion", 0.1), number("sourceScaleFactor", 1.0), number("tnom", 27.0),
                                   number("timeUnit", 1.0), number("timePrecision", 1.0),
                                   text("cwd", std::filesystem::current_path().string()), text("module", module), text("instance", module), text("path", module)};
    std::string plus;   // $test$plusargs, $value$plusargs (LRM 9.12): one per line
    for (const std::string& p : tb.plusargs) plus += (plus.empty() ? "" : "\n") + p;
    table.push_back(text("$plusargs", plus));
    device.setSimParams(table);
  }

  void evalAt(const PointInfo& pi, DeviceResult& r, bool tangents) {
    DevicePoint p;
    p.reportAt = pi.reportAt;
    p.x = x;
    p.temperature = tb.temperature;
    p.abstime = pi.time;
    p.dt = pi.dt;
    p.analysis = pi.analysis;
    p.analysisName = tb.analysisName;
    p.initialStep = pi.initialStep;
    p.finalStep = pi.finalStep;
    p.tangents = tangents;
    p.iteration = pi.iteration;
    p.smallSignal = pi.smallSignal;
    p.freq = pi.freq;
    device.eval(p, r);
  }

  // ---- small signal -------------------------------------------------------------------------------
  // The device's small-signal admittance at the accepted point x (DevicePoint::smallSignal):
  // n rows of 2 (n + 1) columns, real parts then imaginary parts, column n the stimulus.
  bool smallSignalEval(double time, double f, uint8_t mode, std::vector<double>& jac) {
    PointInfo pi;
    pi.time = time;
    pi.analysis = AnalysisKind::Ac;
    pi.smallSignal = mode;
    pi.freq = f;
    pi.iteration = 1;
    DeviceResult r;
    evalAt(pi, r, true);
    if (!checkEval(r)) return false;
    if (r.jacobian.size() != x.size() * 2 * (x.size() + 1)) {
      status = runUnsupported(err, "a small-signal evaluation of module `" + module + "`");
      return false;
    }
    jac = std::move(r.jacobian);
    return true;
  }

  // An ac analysis at each `//! frequencies` value around the accepted operating point: the
  // free unknowns solve Y(j w) X = -stimulus (a held unknown is a source without ac part).
  bool acSweep(double time) {
    const size_t N = x.size(), W = N + 1;
    std::vector<size_t> freeIdx;
    for (size_t i = 0; i < N && tb.solve; ++i)
      if (!held[i]) freeIdx.push_back(i);
    const size_t n = freeIdx.size();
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
      solveDense(a, b, 2 * n);
      std::vector<double> re(N, 0.0), im(N, 0.0);
      for (size_t j = 0; j < n; ++j) re[freeIdx[j]] = b[j], im[freeIdx[j]] = b[n + j];
      if (tb.print == TbPrint::Residual) {
        out += "--- ac f = " + formatShortest(f) + " ---\n";
        for (size_t i = 0; i < N; ++i) out += "  x[" + unknowns[i].name + "] = (" + sci(re[i]) + ", " + sci(im[i]) + ")\n";
      }
      if (options.observer) options.observer->smallSignal(f, re, im);
    }
    return true;
  }

  // `//! acdyn` and `//! acstim` at the last accepted point: two `ok=` lines per acdyn row
  // (real and imaginary part), one per acstim source.
  bool acChecks(double time) {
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

  static bool finite(const std::vector<double>& v) {
    for (double d : v)
      if (!std::isfinite(d)) return false;
    return true;
  }

  // Newton's method on the unknowns that no directive holds. Returns false (with the
  // message printed) if it fails. `r` is the evaluation at the solution.
  bool solvePoint(PointInfo& pi, DeviceResult& r) {
    std::vector<size_t> freeIdx;
    for (size_t i = 0; i < x.size(); ++i)
      if (!fixed[i]) freeIdx.push_back(i);
    if (!tb.solve || freeIdx.empty()) {
      pi.iteration = 1;
      evalAt(pi, r, true);
      out += r.debugText;
      return checkEval(r);
    }
    const size_t n = freeIdx.size(), nU = x.size();
    constexpr int kMaxIterations = 100, kMaxHalvings = 60;
    std::vector<double> good = x;
    for (int iteration = 0; iteration < kMaxIterations; ++iteration) {
      pi.iteration = iteration + 1;
      evalAt(pi, r, true);
      out += r.debugText;
      if (!checkEval(r)) return false;
      bool ok = finite(r.residual) && finite(r.jacobian);
      // Non-finite: halve the step back towards the last good iterate.
      for (int h = 0; !ok && h < kMaxHalvings; ++h) {
        for (size_t i : freeIdx) x[i] = 0.5 * (x[i] + good[i]);
        evalAt(pi, r, true);
        if (!checkEval(r)) return false;
        ok = finite(r.residual) && finite(r.jacobian);
      }
      if (!ok) {
        out += "error: the residual of module `" + module + "` is not finite at this point\n";
        status = kRunFailed;
        return false;
      }
      good = x;
      std::vector<double> a(n * n), b(n);
      for (size_t i = 0; i < n; ++i) {
        b[i] = -r.residual[freeIdx[i]];
        for (size_t j = 0; j < n; ++j) a[i * n + j] = r.jacobian[freeIdx[i] * nU + freeIdx[j]];
      }
      solveDense(a, b, n);
      bool converged = true;
      size_t worst = 0;
      double worstRatio = 0.0;
      for (size_t j = 0; j < n; ++j) {
        size_t i = freeIdx[j];
        double tol = unknowns[i].abstol + 1e-12 * std::fabs(x[i]);
        double ratio = std::fabs(b[j]) / tol;
        if (!(std::fabs(b[j]) <= tol)) converged = false;
        if (ratio > worstRatio || !std::isfinite(b[j])) worstRatio = ratio, worst = i;
      }
      for (size_t j = 0; j < n; ++j) x[freeIdx[j]] += b[j];   // the update is always taken
      if (converged && !r.limited && !r.vetoed) {
        // The solution is the updated x: the point is evaluated there (same iteration
        // number), and that evaluation is the one printed and accepted. If it vetoes
        // the point ($discontinuity(-1)), the iteration goes on.
        evalAt(pi, r, true);
        if (!checkEval(r)) return false;
        if (!r.vetoed) return true;
      }
      if (iteration + 1 == kMaxIterations) {
        out += options.title + ": did not converge after " + std::to_string(kMaxIterations) + " Newton iterations: x[" + unknowns[worst].name + "] still moving\n";
        status = kRunFailed;
        return false;
      }
    }
    return false;
  }

  bool checkEval(const DeviceResult& r) {
    if (r.failure.empty()) return true;
    out += "error: " + r.failure + "\n";
    status = kRunFailed;
    return false;
  }

  void printPoint(const PointInfo& pi, const DeviceResult& r) {
    if (tb.print == TbPrint::Residual) {
      out += "--- point " + std::to_string(solves) + " ---\n";
      for (size_t i = 0; i < x.size(); ++i) out += "  x[" + unknowns[i].name + "] = " + sci(x[i]) + "\n";
      if (pi.time != 0.0 || pi.dt != 0.0) out += "  t = " + sci(pi.time) + "  dt = " + sci(pi.dt) + "\n";
    }
    out += r.text;
    for (const std::string& m : r.messages) out += "warning: " + m + "\n";
    if (tb.print == TbPrint::Residual) {
      const size_t nU = x.size();
      for (size_t i = 0; i < nU; ++i) {
        out += "  res[" + unknowns[i].name + "] = " + sci(r.residual[i]) + "\n";
        if (r.jacobian.size() == nU * nU)
          for (size_t j = 0; j < nU; ++j)
            if (r.jacobian[i * nU + j] != 0.0) out += "    d res[" + unknowns[i].name + "]/d x[" + unknowns[j].name + "] = " + sci(r.jacobian[i * nU + j]) + "\n";
      }
    }
  }

  // ---- one accepted point, and the points an event inside its step asks for ---------------------
  std::vector<uint8_t> held;   // per unknown: a directive holds it

  // Solves the point `pi` (its step starts at `tPrev`, where the held unknowns had the
  // values `before`), prints it and accepts it. If the device finds an event inside the
  // step (DeviceResult::retryAt), the point is dropped; a point at that time is solved
  // and accepted first, the held unknowns on the line between the two points, and then
  // `pi` is solved again from there. 16 levels at most. Returns false if the run ends in
  // a failure (status set).
  // The earliest breakpoint the last accepted point asked for (DeviceResult::breakpoint: a
  // timer's next event, LRM 5.10.3.3). With `//! breakpoints` (a VPI application's banner
  // transient) a step over it is cut there, as for an event the step located, so the event
  // happens at its time and a rejected step backs up between it and the rejected time.
  // Without, the grid is the testbench's alone.
  double nextBreak = INFINITY;
  double lastTime = 0.0;   // of the last accepted point

  bool advance(PointInfo pi, double tPrev, const std::vector<double>& before, int depth) {
    DeviceResult r;
    if (!solvePoint(pi, r)) return false;
    bool atBreak = false;
    if (double tol = 1e-12 * std::max(1.0, std::fabs(pi.time)); tb.breakpoints && pi.dt > 0.0 && !std::isfinite(r.retryAt) && nextBreak > tPrev + tol && nextBreak < pi.time - tol)
      r.retryAt = nextBreak, atBreak = true;
    // VPI hook: an application may reject the solution (back up) or ask for it again.
    if (options.observer && !std::isfinite(r.retryAt) && depth < 16) {   // (not at a point that is cut short)
      int verdict = options.observer->converged(pi.time, pi.dt, pi.analysis, x);
      if (verdict == 2) return advance(pi, tPrev, before, depth + 1);
      if (verdict == 1 && pi.dt > 0.0) r.retryAt = tPrev + 0.5 * (pi.time - tPrev);
    }
    if (pi.dt > 0.0 && std::isfinite(r.retryAt)) {
      double at = r.retryAt;
      if (!(at > tPrev && at < pi.time) || depth == 16) {
        out += "error: an event of module `" + module + "` was located at " + sci(at) + ", not inside (" + sci(tPrev) + ", " + sci(pi.time) + ")\n";
        status = kRunFailed;
        return false;
      }
      if (tb.print == TbPrint::Residual) out += "--- point " + std::to_string(solves) + (atBreak ? ": breakpoint at " : ": crossing located at ") + sci(at) + " ---\n";
      std::vector<double> target = x;
      double f = (at - tPrev) / (pi.time - tPrev);
      for (size_t i = 0; i < x.size(); ++i)
        if (held[i]) x[i] = before[i] + (target[i] - before[i]) * f;
      std::vector<double> mid = x;
      PointInfo early = pi;
      early.time = at;
      early.dt = at - tPrev;
      early.initialStep = early.finalStep = false;
      if (!pi.reportAt.empty() && pi.reportAt.starts_with("t = ")) early.reportAt = "t = " + formatShortest(at);
      if (!advance(early, tPrev, before, depth + 1)) return false;
      if (stopRun) return true;
      for (size_t i = 0; i < x.size(); ++i)
        if (held[i]) x[i] = target[i];
      pi.dt = pi.time - at;
      return advance(pi, at, mid, atBreak ? depth : depth + 1);   // a breakpoint always moves time on
    }
    printPoint(pi, r);
    ++solves;
    device.accept();
    nextBreak = r.breakpoint;
    if (options.observer) {
      options.observer->accepted(pi.time, pi.dt, pi.analysis, pi.initialStep, pi.finalStep, x);
      if (options.observer->stopRequested()) stopRun = true;
    }
    if (r.fatal) {
      status = kRunFailed;
      return false;
    }
    if (r.finish || r.stop) stopRun = true;
    return true;
  }

  // ---- the run ----------------------------------------------------------------------------------
  int run() {
    if (!tb.unsupported.empty()) return runUnsupported(err, "directive `//! " + tb.unsupported[0] + "`");
    module = std::string(device.moduleName());
    unknowns = device.unknowns();
    x.assign(unknowns.size(), 0.0);
    fixed.assign(unknowns.size(), 0);
    publishSimParams();

    // Unknowns a directive holds. `bias` is one value for the whole run; `sweep` and
    // `wave` are filled in per point.
    struct Held {
      size_t index;
      double sign;
      const TbBinding* binding;
    };
    std::vector<Held> biases, sweeps, waves;
    auto hold = [&](const std::vector<TbBinding>& from, std::vector<Held>& to) -> int {
      for (const TbBinding& b : from) {
        size_t index;
        double sign;
        std::string why;
        if (!resolve(b.unknown, index, sign, why)) return b.unknown.kind == TbUnknown::PortFlow ? runUnsupported(err, why) : usage("line " + std::to_string(b.line) + ": " + why);
        to.push_back(Held{index, sign, &b});
        fixed[index] = 1;
      }
      return kRunOk;
    };
    if (int s = hold(tb.biases, biases); s != kRunOk) return s;
    if (int s = hold(tb.sweeps, sweeps); s != kRunOk) return s;
    if (int s = hold(tb.waves, waves); s != kRunOk) return s;

    // Operating points: the cartesian product of the sweep columns, last one fastest.
    std::vector<size_t> radix;
    size_t points = 1;
    for (uint32_t col : tb.sweepOrder) {
      size_t count = (col & 0x80000000u) ? tb.psweeps[col & 0x7fffffffu].values.size() : tb.sweeps[col].values.size();
      radix.push_back(count);
      points *= count;
      if (points > 4096) return usage("more than 4096 operating points");
    }
    std::vector<double> times = tb.times.empty() ? std::vector<double>{0.0} : tb.times;
    const bool grid = times.size() >= 2;
    AnalysisKind analysis = tb.analysisSet ? tb.analysis : grid ? AnalysisKind::Tran : AnalysisKind::Dc;

    if (tb.print == TbPrint::Residual) out += "=== " + options.title + " ===\n";
    if (options.observer) options.observer->begin(module, unknowns, analysis, times);
    struct EndObserver {
      RunObserver* o;
      ~EndObserver() {
        if (o) o->end();
      }
    } endObserver{options.observer};
    for (size_t point = 0; point < points && !stopRun; ++point) {
      // The digits of `point` in the mixed radix of the columns.
      std::vector<size_t> digit(radix.size(), 0);
      for (size_t k = radix.size(), rest = point; k-- > 0;) {
        digit[k] = rest % radix[k];
        rest /= radix[k];
      }
      std::vector<std::pair<std::string, double>> psweep;
      for (size_t k = 0; k < tb.sweepOrder.size(); ++k)
        if (uint32_t col = tb.sweepOrder[k]; col & 0x80000000u) {
          const TbParam& p = tb.psweeps[col & 0x7fffffffu];
          psweep.emplace_back(p.name, p.values[digit[k]]);
        }
      if (point == 0 || !psweep.empty())
        if (!card(psweep)) return status;
      // With a time grid every sweep point is an analysis of its own, with fresh state;
      // otherwise the sweep points are the steps of one analysis.
      if (grid || point == 0) {
        device.reset();
        for (size_t i = 0; i < x.size(); ++i) x[i] = unknowns[i].hasNodeset ? unknowns[i].nodeset : 0.0;
      }
      for (const Held& h : biases) x[h.index] = h.sign * h.binding->values[0];
      for (size_t k = 0; k < tb.sweepOrder.size(); ++k)
        if (uint32_t col = tb.sweepOrder[k]; !(col & 0x80000000u)) x[sweeps[col].index] = sweeps[col].sign * tb.sweeps[col].values[digit[k]];

      nextBreak = INFINITY;
      for (size_t ti = 0; ti < times.size() && !stopRun; ++ti) {
        std::vector<double> before = x;   // the held unknowns as the last accepted point had them
        for (const Held& h : waves) {
          const std::vector<double>& v = h.binding->values;
          x[h.index] = h.sign * v[std::min(ti, v.size() - 1)];   // a short list holds its last value
        }
        PointInfo pi;
        pi.time = times[ti];
        pi.dt = ti == 0 ? 0.0 : times[ti] - times[ti - 1];
        pi.initialStep = grid ? ti == 0 : point == 0;
        pi.finalStep = grid ? ti + 1 == times.size() : point + 1 == points;
        // The first point of a transient is the operating point it starts from; with
        // frequencies, an ac analysis is its operating point, then the small-signal sweep.
        pi.analysis = analysis == AnalysisKind::Tran && ti == 0 ? AnalysisKind::Ic : analysis;
        bool acSweepHere = analysis == AnalysisKind::Ac && !tb.frequencies.empty();
        if (acSweepHere) pi.analysis = AnalysisKind::AcOp;
        // What a report names: the time on a grid, else the innermost swept variable.
        if (grid) {
          pi.reportAt = "t = " + formatShortest(pi.time);
        } else if (!tb.sweepOrder.empty()) {
          uint32_t col = tb.sweepOrder.back();
          size_t d = digit.back();
          pi.reportAt = (col & 0x80000000u) ? tb.psweeps[col & 0x7fffffffu].name + " = " + formatShortest(tb.psweeps[col & 0x7fffffffu].values[d])
                                            : tb.sweeps[col].unknown.text + " = " + formatShortest(tb.sweeps[col].values[d]);
        }
        held.assign(x.size(), 0);
        for (const auto* list : {&biases, &sweeps, &waves})
          for (const Held& h : *list) held[h.index] = 1;
        if (!advance(pi, ti == 0 ? pi.time : times[ti - 1], before, 0)) return status;
        lastTime = pi.time;
        if (acSweepHere && !stopRun && !acSweep(pi.time)) return status;
      }
    }
    if (!acChecks(lastTime)) return status;
    return status;
  }
};

}  // namespace

int runUnsupported(std::string& err, const std::string& what) {
  err += "vamsc: --run: " + what + " is not supported by the reference runner yet\n";
  return kRunUnsupported;
}

std::string formatShortest(double v) {
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  if (std::isnan(v)) return "nan";
  char buf[40];
  auto end = std::to_chars(buf, buf + sizeof(buf), v).ptr;   // shortest form that round-trips; locale-independent
  return std::string(buf, end);
}

int runDevice(Device& device, const Testbench& tb, const RunOptions& options, std::string& out, std::string& err) {
  Runner runner(device, options, tb, out, err);
  return runner.run();
}

}  // namespace vams
