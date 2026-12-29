// What the two testbench runners share (runner.cpp: an analog device; mixed_runner.cpp: a
// device and a digital half): the unknowns a testbench names, the card, one evaluation,
// Newton's method, and the printed point. A plain base: no virtual functions, and where the
// runners differ at every iterate the difference is a template argument.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vams/sim/device.h"
#include "vams/sim/linear_solve.h"
#include "vams/sim/runner.h"
#include "vams/sim/small_signal.h"
#include "vams/sim/testbench.h"

namespace vams {

struct RunnerCore {
  Device& device;
  const RunOptions& options;
  const Testbench& tb;
  std::string& out;
  std::string& err;
  RunnerCore(Device& d, const RunOptions& o, const Testbench& t, std::string& outText, std::string& errText)
      : device(d), options(o), tb(t), out(outText), err(errText) {}

  std::string module;  // the device's module name
  std::span<const DeviceUnknown> unknowns;
  std::vector<double> x;
  std::vector<uint8_t> fixed;  // per unknown: a directive holds it
  int status = kRunOk;
  uint32_t solves = 0;  // counts points, for `--- point N ---`
  bool stopRun = false;

  void start() {
    module = std::string(device.moduleName());
    unknowns = device.unknowns();
    x.assign(unknowns.size(), 0.0);
    fixed.assign(unknowns.size(), 0);
  }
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
        // `gnd`: ground
        std::string a = u.a == "gnd" && !hasNet(u.a) ? std::string() : u.a,
                    b = u.b == "gnd" && !hasNet(u.b) ? std::string() : u.b;
        if ((!a.empty() && !hasNet(a)) || (!b.empty() && !hasNet(b)))
          return why = "module `" + module + "` has no net `" + (!a.empty() && !hasNet(a) ? a : b) + "`", false;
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

  // The unknowns that directives hold, with their bindings. A status other than kRunOk ends the run.
  // portFlows: the runner can hold the flow of a port.
  struct Held {
    size_t index;
    double sign;
    const TbBinding* binding;
  };
  int hold(const std::vector<TbBinding>& from, std::vector<Held>& to, bool portFlows) {
    for (const TbBinding& b : from) {
      if (!portFlows && b.unknown.kind == TbUnknown::PortFlow)
        return runUnsupported(err, "port flow " + b.unknown.text);
      size_t index;
      double sign;
      std::string why;
      if (!resolve(b.unknown, index, sign, why))
        return b.unknown.kind == TbUnknown::PortFlow ? runUnsupported(err, why)
                                                     : usage("line " + std::to_string(b.line) + ": " + why);
      to.push_back(Held{index, sign, &b});
      fixed[index] = 1;
    }
    return kRunOk;
  }

  // The held unknowns at time t: `bias` one value, `wave` piecewise linear between the declared
  // points (a short list holds its last value). At a declared time the value is that of the
  // segment that ends there, exactly.
  std::vector<Held> biases, waves;
  std::vector<double> times;  // the declared points
  // the first of them, from the second on, that is not before the last t (times.size(): none)
  size_t segment = 1;
  void findSegment(double t) {
    const size_t n = times.size();
    if (segment > 1 && t <= times[segment - 1])  // back: a rejected step, a new analysis
      segment = static_cast<size_t>(
          std::lower_bound(times.begin() + 1, times.begin() + static_cast<std::ptrdiff_t>(segment), t) - times.begin());
    while (segment < n && times[segment] < t) ++segment;
  }
  void applyWaves(double t) {
    if (waves.empty()) return;
    findSegment(t);
    for (const Held& h : waves) {
      const std::vector<double>& v = h.binding->values;
      const size_t n = std::min(v.size(), times.size()), k = segment - 1;
      double value = v.back();
      if (n > 0 && t <= times[0]) {
        value = v[0];
      } else if (segment < n && t == times[segment]) {
        value = v[segment];
      } else if (segment < n) {
        const double span = times[segment] - times[k];
        value = v[k] + (v[segment] - v[k]) * (t - times[k]) / span;
      }
      x[h.index] = h.sign * value;
    }
  }
  // Does a wave change its slope at this declared time?
  bool waveCorner(double t) {
    findSegment(t);
    const size_t s = segment, n = times.size();
    if (s >= n || times[s] != t) return false;
    for (const Held& h : waves) {
      const std::vector<double>& v = h.binding->values;
      auto value = [&](size_t k) {
        return v[std::min(k, v.size() - 1)];
      };
      if (s + 1 == n ||
          (value(s) - value(s - 1)) * (times[s + 1] - t) != (value(s + 1) - value(s)) * (t - times[s - 1]))
        return true;
    }
    return false;
  }
  // Where the step from the accepted point (at `from`) towards `to` ends: at the breakpoint the
  // point asked for (a timer's time, a corner of `transition`: LRM 5.10.3.3, 4.5.8), and no longer than
  // its $bound_step, or than the shortest step there is where that is longer (LRM 9.17.2).
  double stepEnd(double from, double to, double breakpoint, double bound) const {
    const double tol = 1e-12 * std::fabs(to);
    if (breakpoint > from + tol && breakpoint < to - tol) to = breakpoint;
    if (bound < to - from) {
      const double h = std::max(bound, 1e-9 * (times.back() - times.front()));
      if (h < (to - from) * (1 - 1e-9)) to = from + h;
    }
    return to;
  }

  // Parameter values: defaults, then `//! param`, then the current psweep values, then --param.
  bool card(const std::vector<std::pair<std::string, double>>& psweep) {
    std::vector<ParamSetting> settings;
    std::vector<std::pair<std::string, std::string>> setNames;  // (parameter, as written)
    auto set = [&](const std::string& name, double v) -> bool {
      for (const DeviceParam& dp : device.params())
        if (dp.name == name) {
          ParamSetting ps;
          ps.name = dp.aliasOf.empty() ? name : dp.aliasOf;  // an alias sets its parameter (LRM 3.4.7)
          ps.value = v;
          for (const auto& [param, written] : setNames)
            if (param == ps.name && written != name) {
              err += "vamsc: --run: parameter `" + ps.name + "` of module `" + module + "` is given twice, as `" +
                     written + "` and as `" + name + "`\n";
              return false;
            }
          setNames.emplace_back(ps.name, name);
          settings.push_back(std::move(ps));
          return true;
        }
      if (isSimParamOverride(name)) return true;  // a simulator option (publishSimParams)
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
    double time = 0.0;
    double dt = 0.0;    // since the last accepted point
    double step = 0.0;  // what the operators integrate over: `dt`, or the restart from a left limit (mixed_runner.cpp)
    double integral = 0.0, eventTol = 0.0;  // under step control: DevicePoint::dtInt, eventTol, afresh
    bool afresh = false;
    AnalysisKind analysis = AnalysisKind::Dc;
    bool initialStep = false, finalStep = false;
    int iteration = 0;  // the Newton iteration, from 1 ($simparam("iteration"))
    TimeText at;        // what a report names: "t = 1e-09" on a time grid, else empty
    void since(double d) { dt = step = d; }
  };
  std::string swept;  // what a report names in a dc sweep: "drive = 1.375", else empty

  [[gnu::always_inline]] void evalAt(const PointInfo& pi, DeviceResult& r) {
    DevicePoint p;
    p.reportAt = {pi.at.size ? pi.at.text : swept.data(), pi.at.size + swept.size()};  // one of the two is empty
    p.x = x;
    p.temperature = tb.temperature;
    p.abstime = pi.time;
    p.dt = pi.step;
    p.dtInt = pi.integral;
    p.eventTol = pi.eventTol;
    p.afresh = pi.afresh;
    p.analysis = pi.analysis;
    p.analysisName = tb.analysisName;
    p.initialStep = pi.initialStep;
    p.finalStep = pi.finalStep;
    p.tangents = true;
    p.iteration = pi.iteration;
    device.eval(p, r);
    if (shunt > 0.0) [[unlikely]]
      addShunt(r);
  }

  // While an operating point is approached (gminSteps, pseudoTransient): a conductance from every node
  // to `shuntRef`. No solution has one.
  double shunt = 0.0;
  std::vector<double> shuntRef;
  void addShunt(DeviceResult& r) {
    for (uint32_t i : freeIdx)
      if (unknowns[i].kind == DeviceUnknown::Potential && !std::isinf(unknowns[i].abstol)) {
        r.residual[i] += shunt * (x[i] - shuntRef[i]);
        r.jacobian[i * unknowns.size() + i] += shunt;
      }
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

  // An iterate on the way to a solution may leave a function's domain; the solution may not.
  bool usable(const DeviceResult& r) { return r.outsideDomain || checkEval(r); }
  bool checkEval(const DeviceResult& r) {
    if (r.failure.empty()) return true;
    out += "error: " + r.failure + "\n";
    status = kRunFailed;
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

  // The solution at a point: Newton's method on the unknowns that no directive holds, and for an operating
  // point it does not find the two ways below. Returns false (with the message printed) if all fail. `r` is the
  // evaluation at the solution. $fatal at an iterate ends the run, a solution or not (LRM 9.7.3). The equations hold,
  // not only the last step was small (LRM 8.3.3): what a free row is off by is explained by errors of the unknowns
  // within their tolerances. Where the Jacobian vanishes (a saturated tanh) the step is 0 or endless and says nothing.
  // The equation of an unknown without a potential is no equation.
  size_t unsatisfied = 0;  // the row that is not
  bool satisfied(const DeviceResult& r) {
    const size_t nU = unknowns.size();
    const DeviceUnknown* const u = unknowns.data();
    for (uint32_t i : freeIdx) {
      const double* row = r.jacobian.data() + i * nU;
      const double off = std::fabs(r.residual[i]);
      if (off <= std::fabs(row[i]) * u[i].abstol) [[likely]]
        continue;  // its own unknown explains it
      if (std::isinf(u[i].abstol)) continue;
      double sum = 0.0;
      for (size_t j = 0; j < nU; ++j)
        if (row[j] != 0.0 && !std::isinf(u[j].abstol))
          sum += std::fabs(row[j]) * (u[j].abstol + 1e-6 * std::fabs(x[j]));
      if (!(off <= sum)) return unsatisfied = i, false;
    }
    return true;
  }
  // The device is linear: its derivatives elsewhere are those of `r`. Only then does an equation that
  // contradicts the others at an iterate do so everywhere.
  bool linear(PointInfo& pi, const DeviceResult& r) {
    const std::vector<double> at = x;
    for (size_t i : freeIdx) x[i] += 1.0 + 0.5 * std::fabs(x[i]);
    DeviceResult there;
    evalAt(pi, there);
    x = at;
    return there.jacobian == r.jacobian;
  }

  int iterations = 0;             // $simparam("iteration") (LRM 9.15, table 9-27), counted on from here
  std::vector<uint32_t> freeIdx;  // the unknowns no directive holds
  std::vector<double> b;          // the Newton step
  std::vector<double> good;       // the last iterate with a usable residual
  LinearSolver solver;
  void allHeld() {  // once the directives that hold unknowns are read
    freeIdx.clear();
    for (uint32_t i = 0; i < x.size(); ++i)
      if (!fixed[i]) freeIdx.push_back(i);
    b.resize(freeIdx.size());
    solver.select(freeIdx, x.size());
  }
  bool newton(PointInfo& pi, DeviceResult& r) {
    const Found found = solve(pi, r);
    if (found == Found::No) {
      out += trouble;
      if (pi.step > 0.0) out += "note: with `//! tolerance` a step that fails is made shorter\n";
      status = kRunFailed;
    }
    return found == Found::Yes;
  }
  double stepTol = 1e-12;  // of Newton's last step, relative to the unknown
  // No: `trouble` says why; Failed: the run ends (status set, the message printed)
  enum class Found : uint8_t { Yes, No, Failed };
  std::string trouble;
  Found solve(PointInfo& pi, DeviceResult& r) {
    if (!tb.solve || freeIdx.empty()) {
      pi.iteration = ++iterations;
      evalAt(pi, r);
      out += r.debugText;
      return checkEval(r) ? Found::Yes : Found::Failed;
    }
    const bool isStatic = pi.step == 0.0;
    if (isStatic) guess = x;
    Found found = iterate(pi, r, 100);
    if (found == Found::No) {
      const std::string why = trouble;
      for (bool gmin : {true, false}) {
        if (!isStatic || found != Found::No) break;
        x = guess;
        const bool near = gmin ? gminSteps(pi, r) : pseudoTransient(pi, r);
        shunt = 0.0;
        solver.forget();  // the entries of the shunts
        if (near)
          found = iterate(pi, r, 100);
        else if (status != kRunOk)
          found = Found::Failed;
      }
      if (found == Found::No) trouble = why;
    }
    return found;
  }

  // An operating point that Newton's method does not find from where it starts: two ways to come
  // near it, each a sequence of circuits it does solve. True: `x` is where the last of them ended.
  // The answer is Newton's on the circuit itself, from there.
  std::vector<double> guess;
  // A conductance from every node to ground, made smaller from solution to solution.
  bool gminSteps(PointInfo& pi, DeviceResult& r) {
    shuntRef.assign(x.size(), 0.0);
    std::vector<double> at = x;
    double last = 0.0, factor = 10.0;
    shunt = 1e-2;
    for (;;) {
      const Found found = iterate(pi, r, 50);
      if (found == Found::Failed) return false;
      if (found == Found::Yes) {
        if (shunt <= 1e-13) return true;
        at = x;
        last = shunt;
        factor = std::min(factor * factor, 100.0);
      } else {
        x = at;
        if (last == 0.0) {
          if ((shunt *= 100.0) > 1e6) return false;
          continue;
        }
        if ((factor = std::sqrt(factor)) < 1.0001) return false;
      }
      shunt = std::max(last / factor, 1e-13);
    }
  }
  // The transient of the circuit with 1 uF at every node, backward Euler with growing steps, until nothing moves.
  bool pseudoTransient(PointInfo& pi, DeviceResult& r) {
    shuntRef = x;
    double h = 1e-6;
    for (int step = 0; step < 400 && h > 1e-30; ++step) {
      shunt = 1e-6 / h;
      const Found found = iterate(pi, r, 20);
      if (found == Found::Failed) return false;
      if (found == Found::Yes) {
        if (shunt < 1e-13) return true;
        shuntRef = x;
        h *= 4.0;
      } else {
        x = shuntRef;
        h /= 8.0;
      }
    }
    return false;
  }

  Found iterate(PointInfo& pi, DeviceResult& r, const int kMaxIterations) {
    const size_t n = freeIdx.size();
    MatrixScan jacobian;
    constexpr int kMaxHalvings = 60;
    constexpr double kGrowth = 1e6;
    good = x;
    double goodNorm = 0.0;
    for (int iteration = 0; iteration < kMaxIterations; ++iteration) {
      pi.iteration = ++iterations;
      evalAt(pi, r);
      if (!fatalAtIteration(r)) return Found::Failed;  // the iterate's output goes with it, $debug's too
      out += r.debugText;
      if (!usable(r)) return Found::Failed;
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
        evalAt(pi, r);
        if (!usable(r)) return Found::Failed;
        ok = acceptable();
      }
      if (!ok) ok = finite(r.residual) && jacobian.finite;
      if (!ok) {
        trouble = r.failure.empty() ? "error: the residual of module `" + module + "` is not finite at this point\n"
                                    : "error: " + r.failure + "\n";
        return Found::No;
      }
      good = x;
      goodNorm = residualNorm(r, freeIdx);
      for (size_t i = 0; i < n; ++i) b[i] = std::isinf(unknowns[freeIdx[i]].abstol) ? 0.0 : -r.residual[freeIdx[i]];
      const Contradiction left = solver.solve(r.jacobian, jacobian, b);
      bool converged = true;
      size_t worst = 0;
      double worstRatio = 0.0;
      for (size_t j = 0; j < n; ++j) {
        size_t i = freeIdx[j];
        double tol = unknowns[i].abstol + stepTol * std::fabs(x[i]);
        double ratio = std::fabs(b[j]) / tol;
        if (!(std::fabs(b[j]) <= tol)) converged = false;
        if (ratio > worstRatio || !std::isfinite(b[j])) worstRatio = ratio, worst = i;
      }
      bool still = true;                                     // the iterate still moves
      for (size_t j = 0; j < n; ++j) x[freeIdx[j]] += b[j];  // the update is always taken
      if (converged && !r.limited && !r.vetoed) {
        double size = 0.0;
        for (double v : x) size = std::max(size, std::fabs(v));
        if (left.significant(size) && shunt == 0.0 && linear(pi, r)) {
          out += "error: the equations of module `" + module + "` have no solution at this point: the one of `" +
                 unknowns[freeIdx[left.equation]].name +
                 "` contradicts the others (a loop of potential sources, or a flow that has nowhere to go)\n";
          status = kRunFailed;
          return Found::Failed;
        }
        // The solution is the updated x: the point is evaluated there (same iteration
        // number), and that evaluation is the one printed and accepted. If it vetoes
        // the point ($discontinuity(-1)), the iteration goes on.
        evalAt(pi, r);
        if (shunt > 0.0 ? !usable(r) : !checkEval(r)) return Found::Failed;
        if (!r.vetoed) {
          if (satisfied(r)) return Found::Yes;
          still = false;
        }
      }
      if (iteration + 1 == kMaxIterations) {
        trouble = options.title + ": did not converge after " + std::to_string(kMaxIterations) +
                  " Newton iterations: " +
                  (still ? "x[" + unknowns[worst].name + "] still moving\n"
                         : "the equation of `" + unknowns[unsatisfied].name + "` is off by " +
                               sci(r.residual[unsatisfied]) + "\n");
        return Found::No;
      }
    }
    return Found::No;
  }

  // The transcript of a point: its values `at`, then what it printed and its equations.
  [[gnu::always_inline]] void printValues(const PointInfo& pi, const std::vector<double>& at) {
    if (tb.print == TbPrint::Residual) writeValues(pi, at);
  }
  [[gnu::always_inline]] void printResult(const DeviceResult& r) {
    if (!r.text.empty()) out += r.text;
    for (const std::string& m : r.messages) out += "warning: " + m + "\n";
    if (tb.print == TbPrint::Residual) writeEquations(r);
  }
  void writeValues(const PointInfo& pi, const std::vector<double>& at) {
    out += "--- point " + std::to_string(solves) + " ---\n";
    for (size_t i = 0; i < at.size(); ++i) out += "  x[" + unknowns[i].name + "] = " + sci(at[i]) + "\n";
    if (pi.time != 0.0 || pi.dt != 0.0) out += "  t = " + sci(pi.time) + "  dt = " + sci(pi.dt) + "\n";
  }
  void writeEquations(const DeviceResult& r) {
    const size_t nU = unknowns.size();
    for (size_t i = 0; i < nU; ++i) {
      out += "  res[" + unknowns[i].name + "] = " + sci(r.residual[i]) + "\n";
      if (r.jacobian.size() == nU * nU)
        for (size_t j = 0; j < nU; ++j)
          if (r.jacobian[i * nU + j] != 0.0)
            out += "    d res[" + unknowns[i].name + "]/d x[" + unknowns[j].name +
                   "] = " + sci(r.jacobian[i * nU + j]) + "\n";
    }
  }

  // ---- step control ---------------------------------------------------------------------------
  // The step controller, where the testbench or the command line asks for one. A status other than kRunOk ends the run.
  StepControl control;
  StepOptions stepOptions;
  std::vector<ChargeSite> chargeSites;
  int controlSteps() {
    stepOptions = tb.step;
    std::string why;
    if (!options.tolerance.empty() && !parseTolerance(options.tolerance, stepOptions, why))
      return usage("--tolerance: " + why);
    if (stepOptions.on && times.size() < 2) stepOptions.on = false;  // no transient
    if (stepOptions.on && !tb.solve) return usage("`//! tolerance` needs `//! solve`");
    if (stepOptions.on && !device.chargeSites(chargeSites, why)) return runUnsupported(err, why);
    return kRunOk;
  }
  // The last accepted point: its time, what it asked for (stepEnd), and under step control its unknowns and those of
  // the point before.
  double lastTime = 0.0, nextBreak = INFINITY, nextBound = INFINITY;
  std::vector<double> xLast, xBefore;
  double timeBefore = 0.0;
  double event = NAN;  // where the next point must be: an event was located there

  double nextStop(double end) const { return nextBreak > lastTime + 1e-12 * end && nextBreak < end ? nextBreak : end; }
  // After a discontinuity: the charges and slopes just behind it, from solutions that are no points of
  // the run (StepControl::startShort). They leave no trace, as every evaluation that is not accepted.
  bool startAfresh(const PointInfo& to, DeviceResult& r) {
    control.startShort(lastTime, nextStop(to.time), nextBound);
    do {
      PointInfo pi = to;
      pi.initialStep = pi.finalStep = false;
      pi.time = lastTime + control.after();
      pi.since(pi.time - lastTime);
      if (pi.at.size) pi.at.set(pi.time);
      pi.integral = control.formShort();
      pi.afresh = true;
      device.chargeHistory(control.history());
      applyWaves(pi.time);
      const Found found = solve(pi, r);
      if (found == Found::Failed) return false;
      if (found == Found::No) {
        x = xLast;
        control.settle();
        return true;
      }
      readSolution();
    } while (!control.settled());
    return true;
  }
  // How the step to `pi` forms its derivatives, and where Newton's method starts.
  void formStep(PointInfo& pi) {
    pi.integral = control.form(pi.dt);
    pi.afresh = control.euler();
    pi.eventTol = control.reltol() * pi.dt;
    device.chargeHistory(control.history());
    if (control.smooth())
      for (const double ahead = pi.dt / (lastTime - timeBefore); uint32_t i : freeIdx)
        x[i] = xLast[i] + (xLast[i] - xBefore[i]) * ahead;
  }
  void dropPoint() {
    x = xLast;
    event = NAN;
  }
  bool shorterStep(const PointInfo& pi) {  // where the last one had no solution
    dropPoint();
    control.failed();
    if (!control.tooShort()) return true;
    out += trouble + "error: at t = " + formatShortest(lastTime) + " no step is short enough (down to " + sci(pi.dt) +
           ")\n";
    status = kRunFailed;
    return false;
  }
  void acceptStep(double t, bool restart) {
    control.accept(t);
    if (restart) control.restart();
    event = NAN;
    std::swap(xBefore, xLast);
    xLast = x;
    timeBefore = lastTime;
  }

  // The charges of the last evaluation, into the controller. True: an integral was reset.
  bool readSolution() {
    const bool reset = device.charges(control.charge(), control.slope());
    control.solved();
    return reset;
  }

  SmallSignal smallSignal() { return SmallSignal{device, tb, options, module, unknowns, x, fixed, out, err, status}; }
};

// The observer (the VPI) sees one analysis, from here to the end of the scope.
class Observed {
 public:
  Observed(const RunnerCore& run, AnalysisKind analysis, std::vector<double>& times) : o_(run.options.observer) {
    if (!o_) return;
    if (!run.tb.frequencies.empty()) o_->frequencies(run.tb.frequencies.front(), run.tb.frequencies.back());
    o_->begin(run.module, run.unknowns, analysis, times);
  }
  Observed(const Observed&) = delete;
  ~Observed() {
    if (o_) o_->end();
  }

 private:
  RunObserver* o_;
};

}  // namespace vams
