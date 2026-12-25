// The reference runner (see sim/runner.h for what it does). It knows a device only
// through sim/device.h.
#include "vams/sim/runner.h"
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
    std::string plus;   // $test$plusargs, $value$plusargs (LRM 9.12): one per line
    for (const std::string& p : tb.plusargs) plus += (plus.empty() ? "" : "\n") + p;
    table.push_back(text("$plusargs", plus));
    applySimParamOverrides(tb, table);
    device.setSimParams(table);
  }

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
      evalAt(pi, r);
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

  // ---- one accepted point, and the points an event inside its step asks for ---------------------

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

  bool advance(PointInfo pi, double tPrev, const std::vector<double>& before, int depth) {
    DeviceResult& r = result;   // not read any more once another point is solved below
    if (!newton(pi, r)) return false;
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
        if (fixed[i]) x[i] = before[i] + (target[i] - before[i]) * f;
      std::vector<double> mid = x;
      PointInfo early = pi;
      early.time = at;
      early.since(at - tPrev);
      early.initialStep = early.finalStep = false;
      if (pi.at.size) early.at.set(at);
      if (!advance(early, tPrev, before, depth + 1)) return false;
      if (stopRun) return true;
      for (size_t i = 0; i < x.size(); ++i)
        if (fixed[i]) x[i] = target[i];
      pi.since(pi.time - at);
      return advance(pi, at, mid, atBreak ? depth : depth + 1);   // a breakpoint always moves time on
    }
    // LRM 5.10.2: final_step happens at the end of the simulation $finish makes, too: the
    // accepted solution is evaluated as the last one.
    if (r.finish && !r.initialFinish && !pi.finalStep) {
      pi.finalStep = true;
      evalAt(pi, r);
      if (!checkEval(r)) return false;
    }
    printValues(pi, x);
    printResult(r);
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
    start();
    publishSimParams();

    // `bias` is one value for the whole run; `sweep` and `wave` are filled in per point.
    std::vector<Held> biases, sweeps, waves;
    auto holdAll = [&] {
      biases.clear(), sweeps.clear(), waves.clear();
      int s = hold(tb.biases, biases, true);
      if (s == kRunOk) s = hold(tb.sweeps, sweeps, true);
      if (s == kRunOk) s = hold(tb.waves, waves, true);
      if (s == kRunOk) allHeld();
      return s;
    };
    if (int s = holdAll(); s != kRunOk) return s;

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
    const Observed observed(*this, analysis, times);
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
      const bool changed = unknowns.data() != device.unknowns().data();   // another structure (StructuredDevice)
      if (changed) {
        start();
        if (int s = holdAll(); s != kRunOk) return s;
      }
      // With a time grid every sweep point is an analysis of its own, with fresh state;
      // otherwise the sweep points are the steps of one analysis.
      if (grid || point == 0 || changed) {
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
        pi.since(ti == 0 ? 0.0 : times[ti] - times[ti - 1]);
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
        }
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
