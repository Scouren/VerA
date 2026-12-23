// The mixed-signal runner (see sim/mixed.h). The analog half is solved as the reference
// runner solves it (sim/runner.cpp: Newton with dense LU, backward Euler); the time
// points are the declared ones plus the digital event times the coupling asks for.
//
// A solution is tentative until the analog time moves on: digital activity at the same
// time may change a value the analog block reads, and the point is then solved again
// from the same accepted state (Device: an evaluation that is not accepted leaves no
// trace). The tentative solution becomes final (printed, accepted, its A2D values
// written into the digital half) when the next solve is at a later time, and at the end.
#include <algorithm>
#include <string_view>
#include <set>
#include <bit>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <optional>

#include "vams/sim/context.h"
#include "vams/sim/linear_solve.h"
#include "vams/sim/mixed.h"
#include "vams/sim/small_signal.h"
#include "vams/sim/transcript.h"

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
  return s.substr(0, e) + "e" + std::to_string(std::atoi(s.c_str() + e + 1));
}

struct Mixed {
  Device& device;
  AnalogCells& cells;
  const MixedLinks& links;
  const Testbench& tb;
  const MixedOptions& options;
  std::string& out;
  std::string& err;
  Mixed(Device& d, AnalogCells& c, const MixedLinks& l, const Testbench& t, const MixedOptions& o, std::string& outText, std::string& errText)
      : device(d), cells(c), links(l), tb(t), options(o), out(outText), err(errText) {}

  std::string module;
  std::span<const DeviceUnknown> unknowns;
  std::vector<double> x;
  std::vector<uint8_t> fixed;
  int status = kRunOk;
  uint32_t solves = 0;
  bool stopRun = false;
  std::unique_ptr<DigitalHalf> dig;
  double tick = 1.0;

  // ---- the analysis in flight ----
  std::vector<double> times;
  AnalysisKind analysis = AnalysisKind::Tran;
  double finalTime = 0.0;
  std::optional<double> acc, prev;   // the tentative solution's time, the last final one's
  DeviceResult result;               // the tentative solution
  DeviceResult trial;                // of the evaluations in work
  std::vector<double> xAcc;          // its unknowns
  std::vector<uint8_t> fired;        // per flag: the event is delivered to the tentative solution
  std::vector<uint8_t> pending;      // per flag: the event happened since the last solve
  bool newPoint = true;              // the next solve is the first after a final solution
  std::vector<double> lastCount;     // per flag: the digital counter as last seen
  std::vector<double> lastInput;     // per input: the digital value as last seen
  std::vector<double> atEvent;       // per input the statement of an explicit D2A event reads: its value after region 1 of the event's cycle
  std::vector<uint8_t> hits;         // per flag: explicitEvents' scratch
  double target = 0.0;               // the declared time being worked towards
  std::vector<double> lastOutput;    // per output: the value last written into the digital half
  std::vector<double> delivered;     // per event: the analog counter value whose events reached the digital half
  struct Held {
    size_t index;
    double sign;
    const TbBinding* binding;
  };
  std::vector<Held> biases, waves;

  int usage(const std::string& what) {
    err += "vamsc: --run: " + what + "\n";
    return kRunUsage;
  }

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
        std::string a = u.a == "gnd" && !hasNet(u.a) ? std::string() : u.a, b = u.b == "gnd" && !hasNet(u.b) ? std::string() : u.b;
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
        return why = "port flow " + u.text, false;
    }
    return false;
  }

  bool card(const std::vector<std::pair<std::string, double>>& psweep) {
    std::vector<ParamSetting> settings;
    auto set = [&](const std::string& name, double v) -> bool {
      for (const DeviceParam& dp : device.params())
        if (dp.name == name) {
          ParamSetting ps;
          ps.name = name;
          ps.value = v;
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

  void publishSimParams() {
    std::vector<SimParam> table = publishedSimParams(tick, tick, module);
    applySimParamOverrides(tb, table);
    device.setSimParams(table);
  }

  // ---- one solution ---------------------------------------------------------------------------
  struct PointInfo {
    double time = 0.0, dt = 0.0;
    AnalysisKind analysis = AnalysisKind::Dc;
    bool initialStep = false, finalStep = false;
    TimeText at;   // in a transient
    int iteration = 0;
  };
  PointInfo accInfo;

  double restart = 0.0;   // the step from the left limit to the discontinuity (leftLimit); 0: none
  void evalAt(const PointInfo& pi, DeviceResult& r) {
    DevicePoint p;
    p.reportAt = pi.at.view();
    p.x = x;
    p.temperature = tb.temperature;
    p.abstime = pi.time;
    p.dt = restart > 0.0 ? restart : pi.dt;
    p.analysis = pi.analysis;
    p.analysisName = tb.analysisName;
    p.initialStep = pi.initialStep;
    p.finalStep = pi.finalStep;
    p.tangents = true;
    p.iteration = pi.iteration;
    device.eval(p, r);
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

  std::vector<uint32_t> freeIdx;   // the unknowns no directive holds
  std::vector<double> b;           // the Newton step
  std::vector<double> good;        // the last iterate with a usable residual
  LinearSolver solver;
  bool newton(PointInfo& pi, DeviceResult& r) {
    freeIdx.clear();
    for (uint32_t i = 0; i < x.size(); ++i)
      if (!fixed[i]) freeIdx.push_back(i);
    if (!tb.solve || freeIdx.empty()) {
      pi.iteration = 1;
      evalAt(pi, r);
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
      pi.iteration = iteration + 1;
      evalAt(pi, r);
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
        evalAt(pi, r);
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
      for (size_t j = 0; j < n; ++j) x[freeIdx[j]] += b[j];
      if (converged && !r.limited && !r.vetoed) {
        double size = 0.0;
        for (double v : x) size = std::max(size, std::fabs(v));
        if (left.significant(size)) {
          out += "error: the equations of module `" + module + "` have no solution at this point: the one of `" + unknowns[freeIdx[left.equation]].name +
                 "` contradicts the others (a loop of potential sources, or a flow that has nowhere to go)\n";
          status = kRunFailed;
          return false;
        }
        evalAt(pi, r);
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

  void printPoint(const PointInfo& pi, const DeviceResult& r) {
    if (tb.print == TbPrint::Residual) {
      out += "--- point " + std::to_string(solves) + " ---\n";
      for (size_t i = 0; i < xAcc.size(); ++i) out += "  x[" + unknowns[i].name + "] = " + sci(xAcc[i]) + "\n";
      if (pi.time != 0.0 || pi.dt != 0.0) out += "  t = " + sci(pi.time) + "  dt = " + sci(pi.dt) + "\n";
    }
    out += eventText;
    eventText.clear();
    out += r.text;
    for (const std::string& m : r.messages) out += "warning: " + m + "\n";
    if (tb.print == TbPrint::Residual) {
      const size_t nU = xAcc.size();
      for (size_t i = 0; i < nU; ++i) {
        out += "  res[" + unknowns[i].name + "] = " + sci(r.residual[i]) + "\n";
        if (r.jacobian.size() == nU * nU)
          for (size_t j = 0; j < nU; ++j)
            if (r.jacobian[i * nU + j] != 0.0) out += "    d res[" + unknowns[i].name + "]/d x[" + unknowns[j].name + "] = " + sci(r.jacobian[i * nU + j]) + "\n";
      }
    }
  }

  // The `wave` values at time t: piecewise linear between the declared points (a short
  // list holds its last value). At a declared time the value is that of the segment that
  // ends there, exactly.
  size_t segment = 1;   // the first declared time from the second on that is not before the last t (times.size(): none)
  void findSegment(double t) {
    const size_t n = times.size();
    if (segment > 1 && t <= times[segment - 1])   // back: a rejected step, a new analysis
      segment = static_cast<size_t>(std::lower_bound(times.begin() + 1, times.begin() + static_cast<std::ptrdiff_t>(segment), t) - times.begin());
    while (segment < n && times[segment] < t) ++segment;
  }
  void applyWaves(double t) {
    findSegment(t);
    for (const Held& h : waves) {
      const std::vector<double>& v = h.binding->values;
      const size_t n = std::min(v.size(), times.size()), k = segment - 1;
      double value = v.back();
      if (n > 0 && t <= times[0]) {
        value = v[0];
      } else if (segment < n) {
        const double span = times[segment] - times[k];
        value = span > 0 ? v[k] + (v[segment] - v[k]) * (t - times[k]) / span : v[segment];
      }
      x[h.index] = h.sign * value;
    }
  }

  // ---- the coupling ---------------------------------------------------------------------------
  double inputValue(const MixedLinks::Link& l) {
    if (l.select) return dig->readSelect(l.sig, l.first, l.last, l.plane, l.elem);
    if (l.plane == 3) return dig->readElement(l.sig, l.elem);   // an element of an array (src/mixed/run.cpp)
    return l.plane ? dig->readPlane(l.sig, l.plane, l.elem) : dig->read(l.sig);
  }
  double outputValue(const MixedLinks::Link& l, std::span<const double> mem, bool accepted) { return l.text ? dig->textNumber(cells.text(l, accepted)) : mem[l.cell]; }
  void setInputs() {
    std::span<double> mem = cells.accepted();
    const bool anyFired = std::ranges::contains(fired, uint8_t(1));
    for (size_t k = 0; k < links.inputs.size(); ++k) {
      double v = links.inputs[k].atEvent && anyFired ? atEvent[k] : inputValue(links.inputs[k]);
      if (links.inputs[k].text) cells.setText(links.inputs[k], dig->textOf(v));
      else if (links.inputs[k].cell < mem.size()) mem[links.inputs[k].cell] = v;
    }
    for (size_t k = 0; k < links.flags.size(); ++k)
      if (links.flags[k].cell < mem.size()) mem[links.flags[k].cell] = fired[k] ? 1.0 : 0.0;
  }
  // After digital activity: did a value or an event the analog block reads change?
  bool digitalChanged() {
    bool any = std::ranges::contains(pending, uint8_t(1));   // seen in region 1b (explicitEvents)
    for (size_t k = 0; k < links.inputs.size(); ++k) {
      if (links.inputs[k].atEvent) continue;   // no implicit sensitivity (LRM 8.4.3.2)
      double v = inputValue(links.inputs[k]);
      if (!(v == lastInput[k] || (std::isnan(v) && std::isnan(lastInput[k])))) any = true;
      lastInput[k] = v;
    }
    for (size_t k = 0; k < links.flags.size(); ++k) {
      double v = dig->read(links.flags[k].sig);
      if (v != lastCount[k]) {
        pending[k] = 1;
        any = true;
      }
      lastCount[k] = v;
    }
    return any;
  }
  static bool same(double a, double b) { return a == b || (std::isnan(a) && std::isnan(b)); }
  // LRM 8.5.3.6, region 1b: the active events of a cycle are done. An explicit D2A event
  // (a flag's counter moved) is noted with the digital values its statement reads: the
  // solutions of this time evaluate the statement with those, not with what the inactive
  // and non-blocking update events make of them. Where the statement of an earlier event of
  // the same time slot would be lost (the same event again, or other values), that event is
  // evaluated here and what its statement assigned is kept.
  bool explicitEvents() {
    if (macroFailed || stopRun) return false;
    bool any = false, again = false, ran = false;
    hits.assign(links.flags.size(), 0);
    for (size_t k = 0; k < links.flags.size(); ++k) {
      double v = dig->read(links.flags[k].sig);
      if (v == lastCount[k]) continue;
      lastCount[k] = v;
      hits[k] = 1;
      any = true;
    }
    if (!any) return false;
    double t = timeOf(dig->now(), target);
    if (acc) t = timeOf(dig->now(), *acc) == *acc ? *acc : t;
    const bool waiting = std::ranges::contains(pending, uint8_t(1));
    const bool solved = !newPoint && acc && t <= *acc && std::ranges::contains(fired, uint8_t(1));   // an event of this time is in the tentative solution
    if (waiting || solved) {
      for (size_t k = 0; k < hits.size(); ++k) again = again || (hits[k] && (pending[k] || (solved && fired[k])));
      for (size_t k = 0; k < links.inputs.size(); ++k)
        if (links.inputs[k].atEvent && !same(atEvent[k], inputValue(links.inputs[k]))) again = true;
    }
    if (again && acc) {
      if (waiting && !(t <= *acc ? solveAgain() : acceptChanged(t))) {
        macroFailed = true;
        return false;
      }
      if (stopRun) return true;
      keepEventState();
      ran = true;
    }
    for (size_t k = 0; k < hits.size(); ++k) pending[k] |= hits[k];
    for (size_t k = 0; k < links.inputs.size(); ++k)
      if (links.inputs[k].atEvent) atEvent[k] = inputValue(links.inputs[k]);
    return ran;
  }
  // The statements of the events in the tentative solution have run for good: what they
  // assigned (the latched cells that differ from an evaluation without the events) is what
  // the next evaluation of this time starts from, and what they printed comes before it.
  void keepEventState() {
    with.assign(cells.evaluated().begin(), cells.evaluated().end());
    std::string text = result.text;
    std::ranges::fill(fired, uint8_t(0));
    DeviceResult& r = trial;
    x = xAcc;
    setInputs();
    evalAt(accInfo, r);
    std::span<const double> without = cells.evaluated();
    std::span<double> base = cells.accepted();
    for (uint32_t c : links.latched)
      if (c < with.size() && c < without.size() && !same(with[c], without[c])) base[c] = with[c];
    evalAt(accInfo, r);   // the same values as with the events, without their statements: the rest of `text` is theirs
    eventText += extraLines(text, r.text);
  }
  std::vector<double> with;
  std::string eventText;   // what the statements of those events printed
  // The lines of `text` beyond those of `common`, if `common` is `text` with lines left out; else none.
  static std::string extraLines(std::string_view text, std::string_view common) {
    std::string extra;
    auto take = [](std::string_view& s) {
      size_t n = s.find('\n');
      std::string_view line = s.substr(0, n == std::string_view::npos ? s.size() : n + 1);
      s.remove_prefix(line.size());
      return line;
    };
    while (!text.empty()) {
      std::string_view line = take(text), rest = common;
      if (!common.empty() && take(rest) == line) common = rest;
      else extra += line;
    }
    return common.empty() ? extra : std::string();
  }

  uint64_t tickAtOrBefore(double t) const {
    double k = std::floor(t / tick * (1 + 1e-12) + 1e-9);
    return k < 0 ? 0 : static_cast<uint64_t>(k);
  }
  uint64_t tickNear(double t) const {
    double k = std::round(t / tick);
    return k < 0 ? 0 : static_cast<uint64_t>(k);
  }
  double timeOf(uint64_t k, double target) const {
    const double perSecond = std::round(1.0 / tick);   // a whole number of ticks: 27 ns is 27.0e-9 (LRM 7.3.6.2), not 27 * 1e-9
    double t = tick < 1.0 ? static_cast<double>(k) / perSecond : static_cast<double>(k) * tick;
    return std::fabs(t - target) <= 1e-12 * std::fabs(target) ? target : t;
  }
  // LRM 8.4.3.2: a probe a digital process reads that changed at a solution: the monitor
  // events of that time see it, also where nothing digital happens (an empty slot).
  void publishProbes(double t) {
    std::span<const double> mem = cells.evaluated();
    bool moved = false;
    lastProbe.resize(links.probes.size(), NAN);
    for (size_t k = 0; k < links.probes.size(); ++k) {
      const MixedLinks::Link& l = links.probes[k];
      if (l.cell >= mem.size()) continue;
      dig->writeNow(l.sig, mem[l.cell], l.elem);
      if (!(mem[l.cell] == lastProbe[k])) moved = true;
      lastProbe[k] = mem[l.cell];
    }
    if (moved) dig->touch(tickAtOrBefore(t));
  }

  // A tentative solution at t, from the last final one.
  bool solve(double t, int depth = 0) {
    PointInfo pi;
    pi.time = t;
    pi.dt = prev ? t - *prev : 0.0;
    bool first = !prev;
    pi.initialStep = first;
    pi.finalStep = t == finalTime;
    pi.analysis = analysis == AnalysisKind::Tran && first ? AnalysisKind::Ic : analysis;
    if (times.size() >= 2) pi.at.set(t);
    if (!acc || *acc != t) {
      // Start Newton from the last solution, the waves at t.
      if (!xAcc.empty()) x = xAcc;
    }
    for (const Held& h : biases) x[h.index] = h.sign * h.binding->values[0];
    applyWaves(t);
    for (size_t k = 0; k < fired.size(); ++k) {
      fired[k] = newPoint ? pending[k] : (fired[k] | pending[k]);
      pending[k] = 0;
    }
    newPoint = false;
    setInputs();
    DeviceResult& r = trial;
    if (!newton(pi, r)) return false;
    // An observer may reject the solution (Verilog-AMS 12.31.3 acbConvergenceTest, 12.36):
    // it leaves no trace, and the runner backs up halfway into the step (or, for 2, solves
    // the same point again), as the reference runner does.
    if (options.observer && prev && pi.dt > 0 && !std::isfinite(r.retryAt) && depth < 16) {
      int verdict = options.observer->converged(t, pi.dt, pi.analysis, x);
      if (verdict == 1 && restart > 0.0) verdict = 2;   // no step to halve: the left limit stands
      if (verdict == 1) return solve(*prev + (t - *prev) / 2, depth + 1);
      if (verdict == 2) return solve(t, depth + 1);
    }
    std::swap(result, trial);
    xAcc = x;
    accInfo = pi;
    acc = t;
    publishProbes(t);
    if (first) {   // 8.4.1: the analog initial blocks and the DC point come before the digital initial blocks
      std::span<const double> mem = cells.evaluated();
      for (size_t k = 0; k < links.outputs.size(); ++k)
        if (const MixedLinks::Link& l = links.outputs[k]; l.cell < mem.size() && outputValue(l, mem, false) != lastOutput[k]) {
          lastOutput[k] = outputValue(l, mem, false);
          dig->writeNow(l.sig, lastOutput[k], l.elem);
        }
    }
    return true;
  }

  // The tentative solution is final.
  bool finish() {
    if (!acc) return true;
    // LRM 5.10.2: final_step happens at the end $finish makes, in either half, too.
    if (!accInfo.finalStep && !result.initialFinish && (result.finish || (dig->finished() && dig->status() == 0))) {
      finalTime = *acc;
      if (!solve(*acc)) return false;
    }
    if (result.unknownRead) {
      out += "error: at t = " + formatShortest(accInfo.time) + " an analog block of module `" + module + "` uses a digital value that has x or z bits (LRM 7.3.2; `===`, `!==` and `case` may test for them), or a `time` of more than 31 bits\n";
      status = kRunFailed;
      return false;
    }
    printPoint(accInfo, result);
    ++solves;
    sim::letOut(out);
    device.accept();
    restart = 0.0;
    if (options.observer) {
      options.observer->accepted(accInfo.time, accInfo.dt, accInfo.analysis, accInfo.initialStep, accInfo.finalStep, xAcc);
      if (options.observer->stopRequested()) stopRun = true;
    }
    prev = acc;
    newPoint = true;
    if (result.fatal) {
      status = result.fatalCode;   // $fatal's finish number (LRM 9.7.3)
      return false;
    }
    if (result.finish || result.stop) stopRun = true;
    // A2D: the analog variables a digital process reads, at the finished time (7.3.6.4).
    std::span<double> mem = cells.accepted();
    uint64_t at = std::max(dig->now(), tickAtOrBefore(*acc));
    for (size_t k = 0; k < links.outputs.size(); ++k) {
      const MixedLinks::Link& l = links.outputs[k];
      if (l.cell >= mem.size()) continue;
      double v = outputValue(l, mem, true);
      if (v == lastOutput[k]) continue;
      lastOutput[k] = v;
      dig->write(l.sig, v, at, l.elem);
    }
    for (size_t k = 0; k < links.events.size(); ++k) delivered[k] = std::min(delivered[k], mem[links.events[k].cell]);
    return true;
  }
  std::vector<double> lastProbe;

  bool accept(double t) {
    if (acc && *acc != t && !finish()) return false;
    if (stopRun) return true;
    return solve(t);
  }
  // LRM 8.4.5: a digital value the analog block reads changes at t. What the analog half does up to
  // t it does with the old value (its cells still hold it): a solution just before t is the left limit.
  // Charges, integrals, delays, ramps and filters go on from it, over the short step to t, with the
  // new value: a restart. The rest of the point (events, variables, its text) is that of the solution
  // at t, which looks back over the whole step.
  static constexpr double kRestart = 1e-6;   // of the step: short to the waveforms, long enough for the difference of two charges
  bool leftLimit(double t) {
    if (restart > 0.0 || !prev || !device.holdsWaveforms()) return true;
    PointInfo pi;
    pi.time = t - kRestart * (t - *prev);
    if (!(pi.time > *prev) || !(pi.time < t)) return true;
    pi.dt = pi.time - *prev;
    pi.analysis = analysis;
    if (times.size() >= 2) pi.at.set(t);
    if (!xAcc.empty()) x = xAcc;
    for (const Held& h : biases) x[h.index] = h.sign * h.binding->values[0];
    applyWaves(pi.time);
    std::span<double> mem = cells.accepted();
    for (const MixedLinks::Link& f : links.flags)
      if (f.cell < mem.size()) mem[f.cell] = 0.0;
    DeviceResult& r = trial;
    if (!newton(pi, r)) return false;
    if (device.acceptWaveforms()) restart = t - pi.time;
    return true;
  }
  // The point of the tentative solution again: digital values have changed.
  bool solveAgain() { return leftLimit(*acc) && solve(*acc); }
  // accept(t) where the digital half has already gone to t and changed values there.
  bool acceptChanged(double t) {
    if (acc && *acc != t && !finish()) return false;
    return stopRun || (leftLimit(t) && solve(t));
  }
  // A2D events of the tentative solution: an analog counter above what the last final
  // solution had (and not delivered yet) is an event at the tick nearest the solution.
  void deliverEvents() {
    std::span<const double> now = cells.evaluated();
    std::span<double> base = cells.accepted();
    for (size_t k = 0; k < links.events.size(); ++k) {
      const MixedLinks::Link& l = links.events[k];
      if (l.cell >= now.size()) continue;
      double count = now[l.cell] - std::max(base[l.cell], delivered[k]);
      if (!(count > 0)) continue;
      delivered[k] = now[l.cell];
      uint64_t at = std::max(dig->now(), tickNear(*acc));
      for (double c = 0; c < count && c < 64; ++c) dig->trigger(l.sig, at, l.elem);
    }
  }

  // Runs the digital slots at or before `horizon`, solving again at the analog time for
  // every change of what the analog block reads.
  bool runDigital(uint64_t horizon) {
    uint64_t k;
    bool interpolated = false;
    while (!stopRun && dig->nextTime(k) && k <= horizon) {
      interpolated = readAt(timeOf(k, *acc)) || interpolated;
      macroAtAcc = true;
      dig->runUntil(k);
      macroAtAcc = false;
      if (macroFailed) return false;
      if (dig->finished()) {
        stopRun = true;
        break;
      }
      if (digitalChanged() && acc) {
        if (!solveAgain()) return false;
        deliverEvents();   // an event of the solution again at the same time (absdelta's enable, 5.10.3.4)
      }
    }
    if (interpolated && acc) readAt(*acc);
    return true;
  }
  // LRM 7.3.6.3: a digital read of an analog probe at digital time t, between the last
  // final solution and the tentative one, sees the value interpolated to t; a continuous
  // variable at the tentative solution's own time sees that solution's value (7.3.3).
  bool readAt(double t) {
    if (!acc || !prev || !(t >= *prev) || !(t <= *acc) || !(*acc > *prev)) return false;
    std::span<const double> now = cells.evaluated();
    std::span<const double> base = cells.accepted();
    double f = (t - *prev) / (*acc - *prev);
    for (size_t k = 0; k < links.probes.size(); ++k) {
      const MixedLinks::Link& l = links.probes[k];
      if (l.cell >= now.size() || l.cell >= base.size()) continue;
      double v = f >= 1.0 ? now[l.cell] : base[l.cell] + (now[l.cell] - base[l.cell]) * f;
      if (!(v == lastProbe[k])) {
        dig->writeNow(l.sig, v);
        lastProbe[k] = v;
      }
    }
    if (t == *acc)
      for (size_t k = 0; k < links.outputs.size(); ++k)
        if (const MixedLinks::Link& l = links.outputs[k]; l.cell < now.size() && outputValue(l, now, false) != lastOutput[k]) {
          lastOutput[k] = outputValue(l, now, false);
          dig->writeNow(l.sig, lastOutput[k], l.elem);
        }
    return f < 1.0;
  }

  // One analog step to t_end (before the next digital event).
  bool step(double tEnd) {
    double base = *acc;
    if (!accept(tEnd)) return false;
    if (stopRun) return true;
    for (int cut = 0; cut < 16 && accInfo.dt > 0; ++cut) {
      double at = result.retryAt;
      if (!std::isfinite(at)) break;
      if (!(at > base && at < *acc)) {
        out += "error: an event of module `" + module + "` was located at " + sci(at) + ", not inside (" + sci(base) + ", " + sci(*acc) + ")\n";
        status = kRunFailed;
        return false;
      }
      if (!solve(at)) return false;
    }
    deliverEvents();
    return runDigital(tickAtOrBefore(*acc));
  }

  // ---- one analysis ---------------------------------------------------------------------------
  // LRM 8.5.1: the analog macro-process of a slot (3b) comes after its active, inactive and
  // non-blocking update events and before its monitor events (4), so a $strobe or
  // $monitor of that slot sees the solution. Only where the slot is at the analog time.
  bool macroAtAcc = false, macroFailed = false;
  bool macroProcess() {
    if (!macroAtAcc || stopRun || !acc || macroFailed) return false;
    if (!digitalChanged()) return false;
    if (!solveAgain()) {
      macroFailed = true;
      return false;
    }
    deliverEvents();
    return true;
  }

  double lastTime = 0.0;   // of the last accepted point
  SmallSignal smallSignal() { return SmallSignal{device, tb, options, module, unknowns, x, fixed, out, err, status}; }

  bool analysisRun() {
    dig = options.makeDigital();
    macroFailed = false;
    lastProbe.clear();
    dig->setMacroProcess([this] { return macroProcess(); });
    if (!links.flags.empty()) dig->setExplicitEvents([this] { return explicitEvents(); });
    tick = dig->tick();
    if (!(tick > 0)) tick = 1e-9;
    publishSimParams();
    acc.reset();
    prev.reset();
    restart = 0.0;
    xAcc.clear();
    fired.assign(links.flags.size(), 0);
    pending.assign(links.flags.size(), 0);
    newPoint = true;
    lastCount.assign(links.flags.size(), 0.0);
    lastInput.assign(links.inputs.size(), NAN);
    atEvent.assign(links.inputs.size(), NAN);
    eventText.clear();
    lastOutput.assign(links.outputs.size(), NAN);
    delivered.assign(links.events.size(), 0.0);
    for (size_t k = 0; k < links.flags.size(); ++k) lastCount[k] = dig->read(links.flags[k].sig);
    device.reset();
    for (size_t i = 0; i < x.size(); ++i) x[i] = unknowns[i].hasNodeset ? unknowns[i].nodeset : 0.0;
    // The observer (the VPI) sees the analysis from here to its end, as in the reference runner.
    if (options.observer && !tb.frequencies.empty()) options.observer->frequencies(tb.frequencies.front(), tb.frequencies.back());
    if (options.observer) options.observer->begin(module, unknowns, analysis, times);
    struct EndObserver {
      RunObserver* o;
      ~EndObserver() {
        if (o) o->end();
      }
    } endObserver{options.observer};
    bool sync = !links.outputs.empty() || !links.probes.empty() || !links.events.empty();
    for (size_t i = 0; i < times.size() && !stopRun; ++i) {
      target = times[i];
      uint64_t horizon = tickAtOrBefore(target);
      if (i == 0) {
        // 8.4.1, 8.4.2: activity at or before the first time settles into its DC point.
        if (sync && !solve(target)) return false;
        uint64_t k;
        while (!stopRun && dig->nextTime(k) && k <= horizon) {
          macroAtAcc = true;
          dig->runUntil(k);
          macroAtAcc = false;
          if (macroFailed) return false;
          if (dig->finished()) stopRun = true;
          if (digitalChanged() && acc && !solve(*acc)) return false;
        }
        if (stopRun) break;
        if (!acc || *acc != target) {
          if (!solve(target)) return false;
        }
        deliverEvents();
        if (!runDigital(horizon)) return false;
        continue;
      }
      if (sync) {
        while (!stopRun && *acc < target) {
          double tEnd = target;
          uint64_t k;
          if (dig->nextTime(k) && k <= horizon) tEnd = std::min(tEnd, std::max(timeOf(k, target), *acc));
          if (std::isfinite(result.breakpoint) && result.breakpoint > *acc) tEnd = std::min(tEnd, result.breakpoint);
          if (tEnd <= *acc) {   // a digital event at the analog time: run it, then go on
            if (!runDigital(tickAtOrBefore(*acc))) return false;
            uint64_t k2;
            if (dig->nextTime(k2) && k2 <= tickAtOrBefore(*acc)) continue;
            tEnd = target;
            if (dig->nextTime(k2) && k2 <= horizon) tEnd = std::min(tEnd, timeOf(k2, target));
          }
          if (!step(tEnd)) return false;
        }
        continue;
      }
      // Nothing digital reads the analog half: the digital half runs ahead, and the
      // analog half solves at every time where what it reads changed.
      uint64_t k;
      while (!stopRun && dig->nextTime(k) && k <= horizon) {
        dig->runUntil(k);
        if (macroFailed) return false;
        if (dig->finished()) stopRun = true;
        if (digitalChanged()) {
          double t = timeOf(k, target);
          if (t <= *acc) {
            if (!solveAgain()) return false;
          } else if (!acceptChanged(t)) {
            return false;
          }
        }
      }
      if (stopRun) break;
      if (*acc != target && !accept(target)) return false;
    }
    if (acc && !finish()) return false;
    if (acc) {   // a small-signal analysis around the operating point, with the digital values it has
      lastTime = *acc;
      if (analysis == AnalysisKind::AcOp && !stopRun && !smallSignal().acSweep(lastTime)) return false;
    }
    acc.reset();
    dig->end();
    if (dig->status() != 0) status = kRunFailed;
    return status == kRunOk;
  }

  int run() {
    if (!tb.unsupported.empty()) return runUnsupported(err, "directive `//! " + tb.unsupported[0] + "`");
    if (!tb.limits.empty()) return runUnsupported(err, "directive `//! limit` of a mixed-signal design");
    module = std::string(device.moduleName());
    unknowns = device.unknowns();
    x.assign(unknowns.size(), 0.0);
    fixed.assign(unknowns.size(), 0);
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
    if (int s = hold(tb.waves, waves); s != kRunOk) return s;
    if (!tb.sweeps.empty()) return runUnsupported(err, "a `//! sweep` of a mixed-signal design");
    times = tb.times.empty() ? std::vector<double>{0.0} : tb.times;
    finalTime = times.back();
    analysis = tb.analysisSet ? tb.analysis : times.size() >= 2 ? AnalysisKind::Tran : AnalysisKind::Dc;
    if (analysis == AnalysisKind::Ac && !tb.frequencies.empty()) analysis = AnalysisKind::AcOp;   // the operating point, then the sweep

    // psweep points: each an analysis of its own (a fresh digital half).
    size_t points = 1;
    for (const TbParam& p : tb.psweeps) points *= std::max<size_t>(1, p.values.size());
    if (points > 4096) return usage("more than 4096 operating points");
    if (tb.print == TbPrint::Residual) out += "=== " + options.title + " ===\n";
    for (size_t point = 0; point < points && !stopRun; ++point) {
      std::vector<std::pair<std::string, double>> psweep;
      size_t rest = point;
      std::vector<size_t> digit(tb.psweeps.size());
      for (size_t col = tb.psweeps.size(); col-- > 0;) {
        size_t n = std::max<size_t>(1, tb.psweeps[col].values.size());
        digit[col] = rest % n;
        rest /= n;
      }
      for (size_t col = 0; col < tb.psweeps.size(); ++col)
        if (!tb.psweeps[col].values.empty()) psweep.emplace_back(tb.psweeps[col].name, tb.psweeps[col].values[digit[col]]);
      if (!card(psweep)) return status;
      if (!analysisRun()) return status == kRunOk ? kRunFailed : status;
    }
    if (!stopRun && (!smallSignal().acChecks(lastTime) || !smallSignal().noiseChecks(lastTime))) return status;
    std::string why;
    if (!stopRun && !publishedChecks(device, tb, out, why)) return runUnsupported(err, why);
    return status;
  }
};

}  // namespace

void shareFiles(vams_ctx& ctx, DigitalHalf& half) {
  ctx.foreignSeen.clear();
  ctx.foreignFile = [&half](int64_t fd, std::string& path, bool& write) { return half.file(fd, path, write); };
  ctx.foreignClose = [&half](int64_t fd) { half.closeFile(fd); };
}

int runMixed(Device& device, AnalogCells& cells, const MixedLinks& links, const Testbench& tb, const MixedOptions& options, std::string& out,
             std::string& err) {
  Mixed m(device, cells, links, tb, options, out, err);
  return m.run();
}

std::string compiledText(std::span<const double> cells, const MixedLinks::Link& l) {
  if (l.cell >= cells.size() || l.length >= cells.size()) return {};
  const auto* p = reinterpret_cast<const char*>(static_cast<uintptr_t>(std::bit_cast<uint64_t>(cells[l.cell])));
  return p ? std::string(p, static_cast<size_t>(cells[l.length])) : std::string();
}
void setCompiledText(std::span<double> cells, const MixedLinks::Link& l, std::string_view text) {
  static std::set<std::string, std::less<>> kept;   // the cells point into it: the texts live as long as the program
  auto it = kept.find(text);
  if (it == kept.end()) it = kept.emplace(text).first;
  if (l.cell >= cells.size() || l.length >= cells.size()) return;
  cells[l.cell] = std::bit_cast<double>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(it->data())));
  cells[l.length] = static_cast<double>(it->size());
}

}  // namespace vams
