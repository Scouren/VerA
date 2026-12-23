// The reference runner (see sim/runner.h for what it does). It knows a device only
// through sim/device.h.
#include "vams/sim/runner.h"
#include "vams/sim/small_signal.h"
#include "vams/sim/linear_solve.h"
#include "vams/sim/transcript.h"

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
      if (isSimParamOverride(name)) return true;   // a simulator option (publishSimParams)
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
    TimeText at;                 // of a point on a time grid
    std::string_view reportAt;   // in a dc sweep: "drive = 1.375"
    std::string_view where() const { return at.size ? at.view() : reportAt; }
    int iteration = 0;      // the Newton iteration, from 1 ($simparam("iteration"))
    uint8_t smallSignal = 0;   // DevicePoint::smallSignal
    double freq = 0.0;
  };

  // The simulation parameters of LRM 9.15, table 9-27, as this runner has them. The
  // iteration and the analysis are the point's.
  void publishSimParams() {
    auto text = [](std::string name, std::string value) {
      SimParam sp;
      sp.name = std::move(name);
      sp.isString = true;
      sp.text = std::move(value);
      return sp;
    };
    std::vector<SimParam> table = publishedSimParams(options.timeUnit, options.timePrecision, module);
    std::string plus;   // $test$plusargs, $value$plusargs (LRM 9.12): one per line
    for (const std::string& p : tb.plusargs) plus += (plus.empty() ? "" : "\n") + p;
    table.push_back(text("$plusargs", plus));
    applySimParamOverrides(tb, table);
    device.setSimParams(table);
  }

  void evalAt(const PointInfo& pi, DeviceResult& r, bool tangents) {
    DevicePoint p;
    p.reportAt = pi.where();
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

  SmallSignal smallSignal() { return SmallSignal{device, tb, options, module, unknowns, x, held, out, err, status}; }
  bool publishedChecks() {
    std::string why;
    if (!vams::publishedChecks(device, tb, out, why)) return status = runUnsupported(err, why + " of module `" + module + "`"), false;
    return true;
  }
  // `//! limit` (Testbench::Limit) at the last point, from its accepted unknowns. The runner
  // takes a proposed iterate as it is (it limits no argument); the verdict on the iterate
  // before it is the model's.
  bool limitChecks(const PointInfo& last) {
    if (tb.limits.empty()) return true;
    if (device.callsLimit()) return status = runUnsupported(err, "`//! limit` of a model that calls $limit (the runner applies no limiting algorithm)"), false;
    const std::vector<double> proposed = x;
    char buf[96];
    for (size_t k = 0; k < tb.limits.size(); ++k) {
      const Testbench::Limit& l = tb.limits[k];
      const std::string tag = "limit[" + std::to_string(k) + "] ";
      auto at = [&](const TbBinding& b, size_t& index, double& sign) {
        std::string why;
        if (resolve(b.unknown, index, sign, why)) return true;
        status = usage("line " + std::to_string(b.line) + ": " + why);
        return false;
      };
      size_t index;
      double sign;
      x = proposed;
      for (const TbBinding& b : l.old) {
        if (!at(b, index, sign)) return false;
        x[index] = sign * b.values[0];
      }
      PointInfo pi = last;
      pi.iteration = 1;
      DeviceResult r;
      evalAt(pi, r, true);
      x = proposed;
      if (!checkEval(r)) return false;
      for (const TbBinding& b : l.want) {
        if (!at(b, index, sign)) return false;
        double got = sign * x[index], want = b.values[0];
        bool ok = std::fabs(got - want) <= 1e-9 * std::max(std::fabs(want), std::fabs(got));
        std::snprintf(buf, sizeof buf, " got=%g want=%g ok=%d\n", got, want, ok ? 1 : 0);
        out += tag + b.unknown.text + buf;
      }
      if (l.converged >= 0) {
        int got = !r.limited && !r.vetoed;
        std::snprintf(buf, sizeof buf, "converged got=%d want=%d ok=%d\n", got, l.converged, got == l.converged ? 1 : 0);
        out += tag + buf;
      }
    }
    return true;
  }
  static double residualNorm(const DeviceResult& r, const std::vector<uint32_t>& rows) {
    double m = 0.0;
    for (size_t i : rows) m = std::max(m, std::fabs(r.residual[i]));
    return m;
  }
  static bool finite(const std::vector<double>& v) {
    for (double d : v)
      if (!std::isfinite(d)) return false;
    return true;
  }

  // Newton's method on the unknowns that no directive holds. Returns false (with the
  // message printed) if it fails. `r` is the evaluation at the solution.
  // $simparam("iteration") (LRM 9.15, table 9-27): the analog solver's iterations, counted
  // from 1 over the run (one per evaluation of a point that is not solved by Newton).
  int iterations = 0;
  std::vector<uint32_t> freeIdx;   // the unknowns no directive holds
  std::vector<double> b;           // the Newton step
  std::vector<double> good;        // the last iterate with a usable residual
  LinearSolver solver;
  bool solvePoint(PointInfo& pi, DeviceResult& r) {
    freeIdx.clear();
    for (uint32_t i = 0; i < x.size(); ++i)
      if (!fixed[i]) freeIdx.push_back(i);
    if (!tb.solve || freeIdx.empty()) {
      pi.iteration = ++iterations;
      evalAt(pi, r, true);
      out += r.debugText;
      return checkEval(r);
    }
    const size_t n = freeIdx.size();
    solver.select(freeIdx, x.size());
    MatrixScan jacobian;
    constexpr int kMaxIterations = 100, kMaxHalvings = 60;
    constexpr double kGrowth = 1e6;
    good = x;
    double goodNorm = 0.0;
    for (int iteration = 0; iteration < kMaxIterations; ++iteration) {
      pi.iteration = ++iterations;
      evalAt(pi, r, true);
      if (!fatalAtIteration(r)) return false;   // the iterate's output goes with it, $debug's too
      out += r.debugText;
      if (!usable(r)) return false;
      // A step that makes the residual non-finite, or a million times larger than at the
      // last good iterate (an exponential overshot: `limexp` of a junction, LRM 4.5.13),
      // is halved back towards that iterate. Past the halvings a finite one is taken.
      auto acceptable = [&] {
        jacobian = scanMatrix(r.jacobian);
        if (!finite(r.residual) || !jacobian.finite) return false;
        return iteration == 0 || residualNorm(r, freeIdx) <= kGrowth * std::max(goodNorm, 1e-300);
      };
      bool ok = acceptable();
      for (int h = 0; !ok && h < kMaxHalvings; ++h) {
        for (size_t i : freeIdx) x[i] = 0.5 * (x[i] + good[i]);
        evalAt(pi, r, true);
        if (!usable(r)) return false;
        ok = acceptable();
      }
      if (!ok) ok = finite(r.residual) && jacobian.finite;
      if (!ok) {
        if (!checkEval(r)) return false;
        out += "error: the residual of module `" + module + "` is not finite at this point\n";
        status = kRunFailed;
        return false;
      }
      good = x;
      goodNorm = residualNorm(r, freeIdx);
      b.resize(n);
      for (size_t i = 0; i < n; ++i) b[i] = std::isinf(unknowns[freeIdx[i]].abstol) ? 0.0 : -r.residual[freeIdx[i]];
      const Contradiction left = solver.solve(r.jacobian, jacobian, b);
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
        double size = 0.0;
        for (double v : x) size = std::max(size, std::fabs(v));
        if (left.significant(size)) {
          out += "error: the equations of module `" + module + "` have no solution at this point: the one of `" + unknowns[freeIdx[left.equation]].name +
                 "` contradicts the others (a loop of potential sources, or a flow that has nowhere to go)\n";
          status = kRunFailed;
          return false;
        }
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

  // $fatal terminates the simulation wherever it is executed (LRM 9.7.3), also at a Newton
  // iterate that is no solution: its line is printed (not the iterate's other output).
  bool fatalAtIteration(const DeviceResult& r) {
    if (!r.fatal) return true;
    out += r.fatalText.empty() ? std::string("fatal: $fatal called at a Newton iteration\n") : r.fatalText;
    status = r.fatalCode;
    return false;
  }
  // An iterate on the way to a solution may leave a function's domain; the solution may not.
  bool usable(const DeviceResult& r) { return r.outsideDomain || checkEval(r); }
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
  DeviceResult result;     // of the point in work
  double lastTime = 0.0;   // of the last accepted point
  PointInfo lastPoint;
  std::string swept;       // the text of PointInfo::reportAt

  bool advance(PointInfo pi, double tPrev, const std::vector<double>& before, int depth) {
    DeviceResult& r = result;   // not read any more once another point is solved below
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
      if (pi.at.size) early.at.set(at);
      if (!advance(early, tPrev, before, depth + 1)) return false;
      if (stopRun) return true;
      for (size_t i = 0; i < x.size(); ++i)
        if (held[i]) x[i] = target[i];
      pi.dt = pi.time - at;
      return advance(pi, at, mid, atBreak ? depth : depth + 1);   // a breakpoint always moves time on
    }
    // LRM 5.10.2: final_step happens at the end of the simulation $finish makes, too: the
    // accepted solution is evaluated as the last one.
    if (r.finish && !r.initialFinish && !pi.finalStep) {
      pi.finalStep = true;
      evalAt(pi, r, true);
      if (!checkEval(r)) return false;
    }
    printPoint(pi, r);
    ++solves;
    sim::letOut(out);
    device.accept();
    nextBreak = r.breakpoint;
    if (options.observer) {
      options.observer->accepted(pi.time, pi.dt, pi.analysis, pi.initialStep, pi.finalStep, x);
      if (options.observer->stopRequested()) stopRun = true;
    }
    if (r.fatal) {
      status = r.fatalCode;   // $fatal's finish number (LRM 9.7.3: used "in an implementation-specific manner")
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
    if (options.observer && !tb.frequencies.empty()) options.observer->frequencies(tb.frequencies.front(), tb.frequencies.back());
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
      std::vector<double> before;
      for (size_t ti = 0; ti < times.size() && !stopRun; ++ti) {
        before = x;   // the held unknowns as the last accepted point had them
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
          pi.at.set(pi.time);
        } else if (!tb.sweepOrder.empty()) {
          uint32_t col = tb.sweepOrder.back();
          size_t d = digit.back();
          swept = (col & 0x80000000u) ? tb.psweeps[col & 0x7fffffffu].name + " = " + formatShortest(tb.psweeps[col & 0x7fffffffu].values[d])
                                            : tb.sweeps[col].unknown.text + " = " + formatShortest(tb.sweeps[col].values[d]);
          pi.reportAt = swept;
        }
        held.assign(x.size(), 0);
        for (const auto* list : {&biases, &sweeps, &waves})
          for (const Held& h : *list) held[h.index] = 1;
        if (!advance(pi, ti == 0 ? pi.time : times[ti - 1], before, 0)) return status;
        lastTime = pi.time;
        lastPoint = pi;
        if (acSweepHere && !stopRun && !smallSignal().acSweep(pi.time)) return status;
      }
    }
    if (!smallSignal().acChecks(lastTime) || !smallSignal().noiseChecks(lastTime)) return status;
    if (!limitChecks(lastPoint)) return status;
    if (!publishedChecks()) return status;
    return status;
  }
};

}  // namespace

int runUnsupported(std::string& err, const std::string& what) {
  err += "vamsc: --run: " + what + " is not supported by the reference runner yet\n";
  return kRunUnsupported;
}

void TimeText::set(double t) {
  text[0] = 't', text[1] = ' ', text[2] = '=', text[3] = ' ';
  char* end = text + 4;
  if (std::isfinite(t)) {
    end = std::to_chars(end, text + sizeof text, t).ptr;   // as formatShortest: at most 24 characters
  } else {
    for (char c : formatShortest(t)) *end++ = c;
  }
  size = static_cast<uint8_t>(end - text);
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
