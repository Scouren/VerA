// The reference runner (see sim/runner.h for what it does). It knows a device only
// through sim/device.h.
#include "vams/sim/runner.h"
#include "vams/sim/format.h"
#include "vams/sim/runner_core.h"
#include "vams/sim/transcript.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>

namespace vams {
namespace {

struct Runner : RunnerCore {
  using RunnerCore::RunnerCore;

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
    std::string plus;  // $test$plusargs, $value$plusargs (LRM 9.12): one per line
    for (const std::string& p : tb.plusargs) plus += (plus.empty() ? "" : "\n") + p;
    table.push_back(text("$plusargs", plus));
    applySimParamOverrides(tb, table);
    device.setSimParams(table);
  }

  bool publishedChecks() {
    std::string why;
    if (!vams::publishedChecks(device, tb, out, why))
      return status = runUnsupported(err, why + " of module `" + module + "`"), false;
    return true;
  }
  // `//! seed`: where a device that limits begins a cold start, and that it sets these unknowns for it.
  bool seedChecks(const PointInfo& last) {
    if (tb.seeds.empty()) return true;
    const std::vector<double> was = std::exchange(x, std::vector<double>(x.size(), 0.0));
    std::vector<double> to;
    std::vector<uint8_t> set;
    std::string why;
    const bool known = device.seed(devicePoint(last), to, set, why);
    x = was;
    if (!known) return status = runUnsupported(err, why + " (`//! seed`)"), false;
    char buf[96];
    for (const TbBinding& b : tb.seeds) {
      size_t index;
      double sign;
      if (!resolve(b.unknown, index, sign, why))
        return status = usage("line " + std::to_string(b.line) + ": " + why), false;
      const double got = sign * to[index], want = b.values[0];
      const bool ok = std::fabs(got - want) <= 1e-9 * std::max(std::fabs(want), std::fabs(got));
      std::snprintf(buf, sizeof buf, " got=%g want=%g ok=%d\n", printable(got), want, ok ? 1 : 0);
      out += "seed " + b.unknown.text + buf;
      out += "seed " + b.unknown.text + " is set ok=" + (set[index] ? "1" : "0") + "\n";
    }
    return true;
  }
  // `//! limit` (Testbench::Limit) at the last point, from its accepted unknowns: they are the iterate, the line has the point before
  // it. A model without $limit takes the iterate as it is, and the verdict on the point before is the model's.
  bool limitChecks(const PointInfo& last) {
    if (tb.limits.empty()) return true;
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
      std::vector<double> limited = proposed;
      if (device.callsLimit()) {
        std::string why;
        if (!device.limit(devicePoint(pi), proposed, limited, why))
          return status = runUnsupported(err, why + " (`//! limit`)"), false;
        r.limited = limited != proposed;
      } else {
        evalAt(pi, r);
      }
      x = proposed;
      if (!checkEval(r)) return false;
      for (const TbBinding& b : l.want) {
        if (!at(b, index, sign)) return false;
        double got = sign * limited[index], want = b.values[0];
        bool ok = std::fabs(got - want) <= 1e-9 * std::max(std::fabs(want), std::fabs(got));
        std::snprintf(buf, sizeof buf, " got=%g want=%g ok=%d\n", printable(got), want, ok ? 1 : 0);
        out += tag + b.unknown.text + buf;
      }
      if (l.converged >= 0) {
        int got = !r.limited && !r.vetoed;
        std::snprintf(buf, sizeof buf, "converged got=%d want=%d ok=%d\n", got, l.converged,
                      got == l.converged ? 1 : 0);
        out += tag + buf;
      }
    }
    return true;
  }

  // ---- from one declared point to the next ---------------------------------------------------------

  DeviceResult result;  // of the point in work
  PointInfo lastPoint;  // the last accepted one, for limitChecks
  static constexpr int kMaxCuts = 16;  // that an application asks for

  // On the way to a point of the grid: the points that were dropped, solved again once the earlier ones are accepted.
  struct Way {
    const PointInfo& to;
    bool grid, controlled;  // a step in time; under step control
    double goal[StepCut::kMost + 1];
    int depth = 0, cuts = 0;  // cuts: dropped points since the last step that had none
    StepCut shorter = {};
  };
  PointInfo nextPoint(const Way& way) {
    PointInfo pi = way.to;
    if (!way.grid) return pi;
    // Without `//! solve` nothing is simulated: the model is evaluated at the times the testbench lists.
    if (!tb.solve)
      pi.time = way.goal[way.depth];
    else if (!way.controlled)
      pi.time = stepEnd(lastTime, way.goal[way.depth], nextBreak, nextBound);
    else if (std::isfinite(event))
      pi.time = event;
    else
      pi.time = control.propose(lastTime, nextStop(way.to.time), nextBound);
    pi.since(pi.time - lastTime);
    if (pi.time != way.to.time) {
      pi.finalStep = false;
      pi.moveTo(pi.time);
    }
    if (way.controlled) formStep(pi);
    applyWaves(pi.time);
    return pi;
  }

  enum class Verdict : uint8_t { Keep, Drop, Fail };
  // Whether the solution at `pi` is a point of the run. An event that the device finds inside the step
  // (DeviceResult::retryAt), an observer that rejects the solution or an error that is too large (StepControl::judge)
  // drop it: a point at an earlier time comes first. `reset`: an integral was reset there.
  Verdict judge(const PointInfo& pi, Way& way, bool& reset) {
    DeviceResult& r = result;
    // VPI hook: an application may reject the solution (back up) or ask for it again.
    if (options.observer && !std::isfinite(r.retryAt) && way.cuts < kMaxCuts) {  // (not at a point that is cut short)
      const int verdict = options.observer->converged(pi.time, pi.dt, pi.analysis, x);
      if (verdict == 2) return ++way.cuts, Verdict::Drop;
      if (verdict == 1 && pi.dt > 0.0) r.retryAt = lastTime + 0.5 * (pi.time - lastTime);
    }
    if (const double at = r.retryAt; pi.dt > 0.0 && std::isfinite(at)) {
      const bool inside = at > lastTime && at < pi.time && way.cuts < StepCut::kMost;
      if (inside) {
        const double end = way.shorter.at(lastTime, pi.time, at);
        if (tb.print == TbPrint::Residual)
          out += "--- point " + std::to_string(solves) + ": crossing located at " + sci(end) + " ---\n";
        ++way.cuts;
        (way.controlled ? event : way.goal[++way.depth]) = end;
        return Verdict::Drop;
      }
      if (!way.controlled) {
        out += "error: an event of module `" + module + "` was located at " + sci(at) + ", not inside (" +
               sci(lastTime) + ", " + sci(pi.time) + ")\n";
        status = kRunFailed;
        return Verdict::Fail;
      }
      // Under step control a point that cannot be told from the last one any more is where the event is.
    }
    if (!control.on()) return Verdict::Keep;
    reset = readSolution();
    if (!way.controlled || control.judge()) return Verdict::Keep;
    dropPoint();
    way.cuts = 0, way.shorter = {};
    return Verdict::Drop;
  }

  // Prints and accepts the solution at `pi`. False if the run ends in a failure.
  bool keep(PointInfo& pi, const Way& way, bool reset) {
    DeviceResult& r = result;
    // LRM 5.10.2: final_step happens at the end of the simulation $finish makes, too: the
    // accepted solution is evaluated as the last one.
    if (r.finish && !r.initialFinish && !pi.finalStep) {
      pi.finalStep = true;
      evalAt(pi, r);
      if (!checkEval(r)) return false;
    }
    const bool declared = pi.time == way.to.time;
    if (!stepOptions.gridText || !way.controlled || declared || std::isfinite(event)) {
      printValues(pi, x);
      printResult(r);
      ++solves;
      sim::letOut(out);
    }
    device.accept();
    if (control.on())
      acceptStep(pi.time, reset || !way.controlled || pi.time == nextBreak || std::isfinite(event) || r.discontinuity ||
                              (declared && waveCorner(pi.time)));
    if (!tb.limits.empty()) lastPoint = pi;
    lastTime = pi.time;
    nextBreak = r.breakpoint;
    nextBound = r.boundStep;
    if (options.observer) {
      options.observer->accepted(pi.time, pi.dt, pi.analysis, pi.initialStep, pi.finalStep, x);
      if (options.observer->stopRequested()) stopRun = true;
    }
    if (r.fatal) {
      status = r.fatalCode;  // $fatal's finish number (LRM 9.7.3: used "in an implementation-specific manner")
      return false;
    }
    if (r.finish || r.stop) stopRun = true;
    return true;
  }

  // Solves, prints and accepts the points up to `to`, a point of the grid.
  // Returns false if the run ends in a failure (status set).
  bool advance(const PointInfo& to) {
    const bool grid = to.dt > 0.0;
    Way way{to, grid, grid && control.on(), {to.time}};
    stepTol = way.controlled ? 1e-3 * control.reltol() : 1e-12;
    for (;;) {
      if (way.controlled && control.fresh() && !startAfresh(to, result)) return false;
      PointInfo pi = nextPoint(way);
      if (way.controlled) {
        const Found found = solve(pi, result);
        if (found == Found::Failed || (found == Found::No && !shorterStep(pi))) return false;
        if (found == Found::No) continue;
      } else if (!newton(pi, result)) {
        return false;
      }
      bool reset = false;
      const Verdict verdict = judge(pi, way, reset);
      if (verdict == Verdict::Fail) return false;
      if (verdict == Verdict::Drop) continue;
      if (!keep(pi, way, reset)) return false;
      if (stopRun) return true;
      way.shorter = {};
      if (way.controlled) {
        if (pi.time == to.time) return true;
        way.cuts = 0;
      } else if (pi.time != way.goal[way.depth]) {
        way.cuts = way.depth;
      } else if (way.depth-- == 0) {
        return true;
      }
    }
  }

  // ---- the run ----------------------------------------------------------------------------------
  std::vector<Held> sweeps;
  int holdAll() {
    biases.clear(), sweeps.clear(), waves.clear();
    int s = hold(tb.biases, biases, true);
    if (s == kRunOk) s = hold(tb.sweeps, sweeps, true);
    if (s == kRunOk) s = hold(tb.waves, waves, true);
    if (s == kRunOk) allHeld();
    return s == kRunOk ? controlSteps() : s;
  }

  // The card and the held unknowns of an operating point. A status other than kRunOk ends the run.
  int startPoint(const std::vector<double>& values, bool first) {
    const auto psweep = sweptParameters(values);
    if ((first || !psweep.empty()) && !card(psweep)) return status;
    const bool changed = unknowns.data() != device.unknowns().data();  // another structure (StructuredDevice)
    if (changed) {
      start();
      if (const int s = holdAll(); s != kRunOk) return s;
    }
    // With a time grid every sweep point is an analysis of its own, with fresh state;
    // otherwise the sweep points are the steps of one analysis.
    if (times.size() >= 2 || first || changed) {
      device.reset();
      control.begin(stepOptions, chargeSites, times.front(), times.back());
      for (size_t i = 0; i < x.size(); ++i) x[i] = unknowns[i].hasNodeset ? unknowns[i].nodeset : 0.0;
    }
    for (const Held& h : biases) x[h.index] = h.sign * h.binding->values[0];
    for (size_t k = 0; k < values.size(); ++k)
      if (const Testbench::SweepColumn c = tb.sweepOrder[k]; !c.parameter)
        x[sweeps[c.index].index] = sweeps[c.index].sign * values[k];
    return kRunOk;
  }
  // The analysis at one operating point; `last`: of the sweep. False if the run ends here.
  bool analyse(AnalysisKind analysis, bool first, bool last) {
    const bool grid = times.size() >= 2, sweep = !tb.frequencies.empty(),
               acSweep = analysis == AnalysisKind::Ac && sweep;
    for (size_t k = 0; k < times.size() && !stopRun; ++k) {
      PointInfo pi;
      pi.time = times[k];
      pi.since(k == 0 ? 0.0 : times[k] - times[k - 1]);
      pi.initialStep = grid ? k == 0 : first;
      pi.finalStep = grid ? k + 1 == times.size() : last;
      // The first point of a transient is the operating point it starts from; with
      // frequencies, an ac analysis is its operating point, then the small-signal sweep.
      pi.analysis = analysis == AnalysisKind::Tran && k == 0   ? AnalysisKind::Ic
                    : acSweep                                  ? AnalysisKind::AcOp
                    : analysis == AnalysisKind::Noise && sweep ? AnalysisKind::NoiseOp
                                                               : analysis;
      if (grid) pi.reportTime = pi.time;
      applyWaves(pi.time);
      if (!advance(pi)) return false;
      if (acSweep && !stopRun && !smallSignal().acSweep(pi.time)) return false;
      if (!tb.noiseSols.empty() && !stopRun && !smallSignal().noiseSweep(pi.time)) return false;
    }
    return true;
  }

  int run() {
    if (!tb.unsupported.empty()) return runUnsupported(err, "directive `//! " + tb.unsupported[0] + "`");
    start();
    publishSimParams();
    times = tb.times.empty() ? std::vector<double>{0.0} : tb.times;
    if (const int s = holdAll(); s != kRunOk) return s;
    size_t points = 0;
    if (const int s = countPoints(points); s != kRunOk) return s;
    const AnalysisKind analysis = tb.analysisSet      ? tb.analysis
                                  : times.size() >= 2 ? AnalysisKind::Tran
                                                      : AnalysisKind::Dc;
    if (tb.print == TbPrint::Residual) out += "=== " + options.title + " ===\n";
    const Observed observed(*this, analysis, times);
    for (size_t point = 0; point < points && !stopRun; ++point) {
      const std::vector<double> values = sweepValues(point);
      if (const int s = startPoint(values, point == 0); s != kRunOk) return s;
      // What a report names without a time grid: the innermost swept variable.
      if (times.size() < 2 && !values.empty())
        swept = tb.nameOf(tb.sweepOrder.back()) + " = " + formatShortest(values.back());
      if (!analyse(analysis, point == 0, point + 1 == points)) return status;
    }
    if (smallSignal().acChecks(lastTime) && smallSignal().noiseChecks(lastTime) && seedChecks(lastPoint) &&
        limitChecks(lastPoint))
      publishedChecks();
    return status;
  }
};

}  // namespace

int runUnsupported(std::string& err, const std::string& what) {
  err += "vera: --run: " + what + " is not supported by the reference runner yet\n";
  return kRunUnsupported;
}

std::string sci(double v) {
  if (std::isnan(v)) return "nan";
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  char buf[32];  // "%.6e", but the exponent without `+` and leading zeros
  const char* const end = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::scientific, 6).ptr;
  char* to = std::find(buf, buf + sizeof buf, 'e') + 1;
  const char* from = to + 1;
  if (*to == '-') ++to;
  while (from + 1 < end && *from == '0') ++from;
  return std::string(buf, std::copy(from, end, to));
}

std::string formatShortest(double v) {
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  if (std::isnan(v)) return "nan";
  char buf[40];
  auto end = std::to_chars(buf, buf + sizeof(buf), v).ptr;  // shortest form that round-trips; locale-independent
  return std::string(buf, end);
}

int runDevice(Device& device, const Testbench& tb, const RunOptions& options, std::string& out, std::string& err) {
  Runner runner(device, options, tb, out, err);
  return runner.run();
}

}  // namespace vams
