// The mixed-signal runner (see sim/mixed.h). The analog half is solved as the reference
// runner solves it (sim/runner_core.h: Newton with a sparse LU, backward Euler); the time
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
#include <optional>
#include <utility>

#include "vams/sim/context.h"
#include "vams/sim/mixed.h"
#include "vams/sim/runner_core.h"
#include "vams/sim/transcript.h"

namespace vams {
namespace {

struct Mixed : RunnerCore {
  AnalogCells& cells;
  const MixedLinks& links;
  const MixedOptions& mixed;
  Mixed(Device& d, AnalogCells& c, const MixedLinks& l, const Testbench& t, const MixedOptions& o, std::string& outText,
        std::string& errText)
      : RunnerCore(d, o, t, outText, errText), cells(c), links(l), mixed(o) {}

  std::unique_ptr<DigitalHalf> dig;
  double tick = 1.0;

  // ---- the analysis in flight ----
  AnalysisKind analysis = AnalysisKind::Tran;
  double finalTime = 0.0;
  std::optional<double> acc, prev;  // the tentative solution's time, the last final one's
  DeviceResult result;              // the tentative solution
  DeviceResult trial;               // of the evaluations in work
  std::vector<double> xAcc;         // its unknowns
  std::vector<uint8_t> fired;       // per flag: the event is delivered to the tentative solution
  std::vector<uint8_t> pending;     // per flag: the event happened since the last solve
  bool newPoint = true;             // the next solve is the first after a final solution
  std::vector<double> lastCount;    // per flag: the digital counter as last seen
  std::vector<double> lastInput;    // per input: the digital value as last seen
  // per input the statement of an explicit D2A event reads: its value after region 1 of the event's cycle
  std::vector<double> atEvent;
  std::vector<uint8_t> hits;       // per flag: explicitEvents' scratch
  double target = 0.0;             // the declared time being worked towards
  std::vector<double> lastOutput;  // per output: the value last written into the digital half
  std::vector<double> delivered;   // per event: the analog counter value whose events reached the digital half

  void publishSimParams() {
    std::vector<SimParam> table = publishedSimParams(tick, tick, module);
    applySimParamOverrides(tb, table);
    device.setSimParams(table);
  }

  // ---- one solution ---------------------------------------------------------------------------
  PointInfo accInfo;
  double restart = 0.0;  // the step from the left limit to the discontinuity (leftLimit); 0: none
  // $simparam("iteration") counts within a solution here; $fatal at an iterate that is none does not end the run.
  bool solution(PointInfo& pi, DeviceResult& r) {
    iterations = 0;
    return newton(pi, r);
  }

  // ---- the coupling ---------------------------------------------------------------------------
  double inputValue(const MixedLinks::Link& l) {
    if (l.plane == MixedLinks::kLeftBound || l.plane == MixedLinks::kRightBound) return static_cast<double>(l.first);
    if (l.select) return dig->readSelect(l.sig, l.first, l.last, l.plane, l.elem);
    if (l.plane == 3) return dig->readElement(l.sig, l.elem);  // an element of an array (src/mixed/run.cpp)
    return l.plane ? dig->readPlane(l.sig, l.plane, l.elem) : dig->read(l.sig);
  }
  double outputValue(const MixedLinks::Link& l, std::span<const double> mem, bool accepted) {
    return l.text ? dig->textNumber(cells.text(l, accepted)) : mem[l.cell];
  }
  void setInputs() {
    std::span<double> mem = cells.accepted();
    const bool anyFired = std::ranges::contains(fired, uint8_t(1));
    for (size_t k = 0; k < links.inputs.size(); ++k) {
      double v = links.inputs[k].atEvent && anyFired ? atEvent[k] : inputValue(links.inputs[k]);
      if (links.inputs[k].text)
        cells.setText(links.inputs[k], dig->textOf(v));
      else if (links.inputs[k].cell < mem.size())
        mem[links.inputs[k].cell] = v;
    }
    for (size_t k = 0; k < links.flags.size(); ++k)
      if (links.flags[k].cell < mem.size()) mem[links.flags[k].cell] = fired[k] ? 1.0 : 0.0;
  }
  void clearFlags() {
    std::span<double> mem = cells.accepted();
    for (const MixedLinks::Link& f : links.flags)
      if (f.cell < mem.size()) mem[f.cell] = 0.0;
  }
  // After digital activity: did a value or an event the analog block reads change?
  bool digitalChanged() {
    bool any = std::ranges::contains(pending, uint8_t(1));  // seen in region 1b (explicitEvents)
    for (size_t k = 0; k < links.inputs.size(); ++k) {
      if (links.inputs[k].atEvent) continue;  // no implicit sensitivity (LRM 8.4.3.2)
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
    // an event of this time is in the tentative solution
    const bool solved = !newPoint && acc && t <= *acc && std::ranges::contains(fired, uint8_t(1));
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
    const std::vector<std::string_view> text = linesOf(result.text);
    vams_ctx* ctx = cells.context();
    const std::vector<vams_files::Op> files = ctx ? ctx->files.log : std::vector<vams_files::Op>();
    std::ranges::fill(fired, uint8_t(0));
    DeviceResult& r = trial;
    x = xAcc;
    setInputs();
    evalAt(accInfo, r);
    std::span<const double> without = cells.evaluated();
    std::span<double> base = cells.accepted();
    for (uint32_t c : links.latched)
      if (c < with.size() && c < without.size() && !same(with[c], without[c])) base[c] = with[c];
    evalAt(accInfo, r);  // the same values as with the events, without their statements: the rest is theirs
    const std::vector<std::string_view> common = linesOf(r.text);
    for (std::string_view line : entriesBeyond<std::string_view>(text, common)) kept.text += line;
    if (ctx) keepFileOps(*ctx, files);
    kept.ends(result, r);
  }
  std::vector<double> with;
  // What the statements of those events did: what they printed, and whether they end the run.
  struct Kept {
    std::string text;
    bool finish = false, stop = false, fatal = false;
    uint8_t fatalCode = 1;
    void ends(const DeviceResult& with, const DeviceResult& without) {
      finish |= with.finish && !without.finish;
      stop |= with.stop && !without.stop;
      if (with.fatal && !without.fatal) fatal = true, fatalCode = with.fatalCode;
    }
  } kept;
  static std::vector<std::string_view> linesOf(std::string_view text) {
    std::vector<std::string_view> lines;
    while (!text.empty()) {
      lines.push_back(text.substr(0, text.find('\n') + 1));  // (no newline: npos + 1 is 0)
      if (lines.back().empty()) lines.back() = text;
      text.remove_prefix(lines.back().size());
    }
    return lines;
  }

  // By how many ticks two times may differ that are meant to be one: never a tick, however long the run is.
  static double hair(double ticks) { return std::min(1e-12 * std::fabs(ticks) + 1e-9, 0.5); }
  uint64_t tickAtOrBefore(double t) const {
    const double ticks = t / tick;
    double k = std::floor(ticks + hair(ticks));
    return k < 0 ? 0 : static_cast<uint64_t>(k);
  }
  uint64_t tickNear(double t) const {
    double k = std::round(t / tick);
    return k < 0 ? 0 : static_cast<uint64_t>(k);
  }
  double timeOf(uint64_t k, double target) const {
    // a whole number of ticks: 27 ns is 27.0e-9 (LRM 7.3.6.2), not 27 * 1e-9
    const double perSecond = std::round(1.0 / tick);
    double t = tick < 1.0 ? static_cast<double>(k) / perSecond : static_cast<double>(k) * tick;
    return std::fabs(t - target) <= std::min(1e-12 * std::fabs(target), 0.5 * tick) ? target : t;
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
    if (prev) return;
    // 8.4.1: the analog initial blocks and the DC point come before the digital initial blocks
    for (size_t k = 0; k < links.outputs.size(); ++k)
      if (const MixedLinks::Link& l = links.outputs[k];
          l.cell < mem.size() && outputValue(l, mem, false) != lastOutput[k]) {
        lastOutput[k] = outputValue(l, mem, false);
        dig->writeNow(l.sig, lastOutput[k], l.elem);
      }
  }

  // A tentative solution at t, from the last final one.
  bool solve(double t) {
    if (!attempt(t)) return false;
    publishProbes(t);
    return true;
  }
  // ... at a time where the digital half has been already: it has changed what the analog one reads, or ended the run.
  bool answered = false;
  bool solveAnswered(double t) {
    answered = true;
    const bool ok = solve(t);
    answered = false;
    return ok;
  }
  // ... of which the digital half knows nothing yet: the step may turn out too long.
  bool attempt(double t, int depth = 0) {
    PointInfo pi;
    pi.time = t;
    pi.since(prev ? t - *prev : 0.0);
    if (restart > 0.0) pi.step = restart;
    bool first = !prev;
    pi.initialStep = first;
    pi.finalStep = t == finalTime;
    pi.analysis = analysis == AnalysisKind::Tran && first ? AnalysisKind::Ic : analysis;
    if (times.size() >= 2) pi.reportTime = t;
    if (!acc || *acc != t) {
      // Start Newton from the last solution, the waves at t.
      // (under step control xAcc may be a solution that was dropped)
      if (!xAcc.empty()) x = controlled() ? xLast : xAcc;
    }
    for (const Held& h : biases) x[h.index] = h.sign * h.binding->values[0];
    applyWaves(t);
    stepTol = controlled() ? 1e-3 * control.reltol() : 1e-12;
    if (early) {
      std::ranges::fill(fired, uint8_t(0));
      clearFlags();
    } else {
      for (size_t k = 0; k < fired.size(); ++k) {
        fired[k] = newPoint ? pending[k] : (fired[k] | pending[k]);
        pending[k] = 0;
      }
      newPoint = false;
      setInputs();
    }
    DeviceResult& r = trial;
    if (controlled()) {
      if (restart > 0.0) {  // at the time of the change: from the left limit
        pi.integral = control.formEuler(restart);
        pi.afresh = true;
        device.chargeHistory(control.history());
      } else {
        formStep(pi);
      }
      iterations = 0;
      const Found found = RunnerCore::solve(pi, r);
      if (found == Found::Failed) return false;
      if (found == Found::No) return tooLong = shorterStep(pi), false;
    } else if (!solution(pi, r)) {
      return false;
    }
    // An observer may reject the solution (Verilog-AMS 12.31.3 acbConvergenceTest, 12.36):
    // it leaves no trace, and the runner backs up halfway into the step (or, for 2, solves
    // the same point again), as the reference runner does.
    if (options.observer && prev && pi.dt > 0 && !std::isfinite(r.retryAt) && depth < 16) {
      int verdict = options.observer->converged(t, pi.dt, pi.analysis, x);
      if (verdict == 1 && answered) verdict = 2;  // the digital half has been here: no way back before this time
      if (verdict == 1) return attempt(*prev + (t - *prev) / 2, depth + 1);
      if (verdict == 2) return attempt(t, depth + 1);
    }
    std::swap(result, trial);
    result.finish |= kept.finish;
    result.stop |= kept.stop;
    if (kept.fatal && !result.fatal) result.fatal = true, result.fatalCode = kept.fatalCode;
    xAcc = x;
    accInfo = pi;
    acc = t;
    if (control.on()) reset = readSolution();
    return true;
  }
  // Under step control: the last attempt had no solution, and a shorter step may have one.
  bool tooLong = false, reset = false;
  bool controlled() const { return control.on() && prev; }

  bool acts(const DeviceResult& r) {
    const vams_ctx* ctx = cells.context();
    return r.finish || r.stop || r.fatal || !r.text.empty() || !kept.text.empty() || (ctx && !ctx->files.log.empty());
  }
  // The tentative solution is final.
  bool finish() {
    if (!acc || prev == acc) return true;  // none, or it is final already
    // LRM 5.10.2: final_step happens at the end $finish makes, in either half, too.
    if (!accInfo.finalStep && !result.initialFinish &&
        (result.finish || (dig->finished() && dig->status() == 0 && timeOf(dig->now(), *acc) <= *acc))) {
      finalTime = *acc;
      if (!solveAnswered(*acc)) return false;
    }
    if (result.unknownRead) {
      out += "error: at t = " + formatShortest(accInfo.time) + " an analog block of module `" + module +
             "` uses a digital value that has x or z bits (LRM 7.3.2; `===`, `!==` and `case` may test for them), or a "
             "`time` of more than 31 bits\n";
      status = kRunFailed;
      return false;
    }
    const bool stop = !prev || restart > 0.0 || std::isfinite(event) || *acc == nextBreak || result.discontinuity ||
                      reset || (control.on() && waveCorner(*acc));
    const std::string eventText = std::exchange(kept, Kept{}).text;
    if (!stepOptions.gridText || stop || std::ranges::binary_search(times, *acc)) {
      printValues(accInfo, xAcc);
      out += eventText;
      printResult(result);
      ++solves;
      sim::letOut(out);
    }
    if (control.on()) {
      x = xAcc;
      acceptStep(*acc, stop);
    }
    device.accept();
    restart = 0.0;
    lastTime = *acc;
    nextBreak = result.breakpoint;
    nextBound = result.boundStep;
    if (options.observer) {
      options.observer->accepted(accInfo.time, accInfo.dt, accInfo.analysis, accInfo.initialStep, accInfo.finalStep,
                                 xAcc);
      if (options.observer->stopRequested()) stopRun = true;
    }
    prev = acc;
    newPoint = true;
    if (result.fatal) {
      status = result.fatalCode;  // $fatal's finish number (LRM 9.7.3)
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

  // The step to t, or to the event the device locates inside it.
  bool accept(double t) {
    if (*acc != t && !finish()) return false;
    if (stopRun) return true;
    if (controlled()) return acceptControlled(t);
    const double base = prev ? *prev : t;
    if (!attempt(t)) return false;
    StepCut shorter;
    for (int cut = 0; cut < StepCut::kMost && accInfo.dt > 0; ++cut) {
      double at = result.retryAt;
      if (!std::isfinite(at)) break;
      if (!(at > base && at < *acc)) {
        out += "error: an event of module `" + module + "` was located at " + sci(at) + ", not inside (" + sci(base) +
               ", " + sci(*acc) + ")\n";
        status = kRunFailed;
        return false;
      }
      if (!attempt(shorter.at(base, *acc, at))) return false;
    }
    publishProbes(*acc);
    return true;
  }
  // The same under step control: to t, or as far as the error allows (LRM 8.4.4: the analog half may reject its own
  // solution; the digital half has not seen it yet).
  bool acceptControlled(double t) {
    if (control.fresh()) {
      PointInfo to;
      to.time = t;
      to.analysis = analysis;
      if (times.size() >= 2) to.reportTime = t;
      x = xAcc;
      clearFlags();
      if (!startAfresh(to, trial)) return false;
    }
    StepCut shorter;
    for (int cuts = 0;;) {
      const double end = std::isfinite(event) ? event : control.propose(lastTime, nextStop(t), nextBound);
      tooLong = false;
      if (!attempt(end)) {
        if (!tooLong) return false;
        continue;
      }
      // (A point that cannot be told from the last one any more is where the event is.)
      if (const double at = result.retryAt; at > lastTime && at < *acc && ++cuts <= StepCut::kMost) {
        event = shorter.at(lastTime, *acc, at);
        continue;
      }
      if (control.judge()) break;
      dropPoint();
      cuts = 0, shorter = {};
    }
    publishProbes(*acc);
    return true;
  }
  // Nothing digital reads the analog half: it goes on alone up to `t`, where the digital half may
  // be already (`early`: with the values it had before, which the cells still hold). The
  // solution at t itself is the caller's.
  bool early = false;
  bool walk(double t, bool digitalAhead) {
    early = digitalAhead;
    bool ok = true;
    if (control.on())  // ... and one at t with the values before
      while (ok && !stopRun && *acc < t) ok = accept(t);
    while (!control.on() && ok && !stopRun)
      if (double end = stepEnd(*acc, t, result.breakpoint, result.boundStep); end < t)
        ok = accept(end);
      else
        break;
    early = false;
    return ok;
  }
  // LRM 8.4.5: a digital value the analog block reads changes at t. What the analog half does up to
  // t it does with the old value (its cells still hold it): a solution just before t is the left limit.
  // Charges, integrals, delays, ramps and filters go on from it, over the short step to t, with the
  // new value: a restart. The rest of the point (events, variables, its text) is that of the solution
  // at t, which looks back over the whole step.
  // of the step: short to the waveforms, long enough for the difference of two charges
  static constexpr double kRestart = 1e-6;
  double crossed = NAN;  // where leftLimit has found an event inside the step: that point comes first
  // `crossings`: nobody has solved t with the old values, so what came to be in this step is known from here alone.
  bool leftLimit(double t, bool crossings = false) {
    crossed = NAN;
    if (restart > 0.0 || !prev || !(device.holdsWaveforms() || (crossings && device.holdsCrossings()))) return true;
    PointInfo pi;
    pi.time = t - kRestart * (t - *prev);
    if (!(pi.time > *prev) || !(pi.time < t)) return true;
    pi.since(pi.time - *prev);
    pi.analysis = analysis;
    if (times.size() >= 2) pi.reportTime = t;
    if (!xAcc.empty()) x = xAcc;
    for (const Held& h : biases) x[h.index] = h.sign * h.binding->values[0];
    applyWaves(pi.time);
    clearFlags();
    DeviceResult& r = trial;
    if (controlled()) formStep(pi);
    if (!solution(pi, r)) return false;
    if (controlled()) readSolution();
    if (crossings) {
      if (r.retryAt > *prev && r.retryAt < pi.time) return crossed = r.retryAt, true;
      device.keepEvents();
    }
    if (!device.acceptWaveforms()) return true;
    restart = t - pi.time;
    if (controlled()) control.accept(pi.time);
    return true;
  }
  // The point of the tentative solution again: digital values have changed. What has happened at this time stays happened:
  // the digital half has had the events of that solution, too. (Not in the operating point, which is still settling.)
  bool solveAgain() {
    if (prev) device.keepEvents();
    return leftLimit(*acc) && solveAnswered(*acc);
  }
  // accept(t) where the digital half has already gone to t and changed values there.
  bool acceptChanged(double t) {
    for (;;) {  // (each round ends later than the one before)
      if (acc && *acc != t && !walk(t, true)) return false;
      if (acc && *acc == t && !stopRun) return solveAgain();
      if (acc && !finish()) return false;
      if (stopRun) return true;
      if (!leftLimit(t, true)) return false;
      if (!std::isfinite(crossed)) return solveAnswered(t);
      early = true;
      const bool ok = accept(crossed);
      early = false;
      if (!ok) return false;
    }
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
        deliverEvents();  // an event of the solution again at the same time (absdelta's enable, 5.10.3.4)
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
        if (const MixedLinks::Link& l = links.outputs[k];
            l.cell < now.size() && outputValue(l, now, false) != lastOutput[k]) {
          lastOutput[k] = outputValue(l, now, false);
          dig->writeNow(l.sig, lastOutput[k], l.elem);
        }
    return f < 1.0;
  }

  // One analog step to t_end (before the next digital event).
  bool step(double tEnd) {
    if (!accept(tEnd)) return false;
    if (stopRun) return true;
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

  // A fresh digital half, and nothing solved yet.
  void startAnalysis() {
    dig = mixed.makeDigital();
    if (vams_ctx* ctx = cells.context()) ctx->shared = dig->files();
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
    kept = {};
    lastOutput.assign(links.outputs.size(), NAN);
    delivered.assign(links.events.size(), 0.0);
    for (size_t k = 0; k < links.flags.size(); ++k) lastCount[k] = dig->read(links.flags[k].sig);
    device.reset();
    for (size_t i = 0; i < x.size(); ++i) x[i] = unknowns[i].hasNodeset ? unknowns[i].nodeset : 0.0;
  }

  // LRM 8.4.1, 8.4.2: activity at or before the first time settles into its DC point.
  bool firstPoint(uint64_t horizon, bool sync) {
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
    if (stopRun) return true;
    if ((!acc || *acc != target) && !solve(target)) return false;
    deliverEvents();
    return runDigital(horizon);
  }

  // Up to `target` where the digital half reads the analog one: from event to event, both together.
  bool inStep(uint64_t horizon) {
    while (!stopRun && *acc < target) {
      double tEnd = target;
      uint64_t k;
      if (dig->nextTime(k) && k <= horizon) tEnd = std::min(tEnd, std::max(timeOf(k, target), *acc));
      if (tEnd <= *acc) {  // a digital event at the analog time: run it, then go on
        const uint64_t here = tickAtOrBefore(*acc);
        if (!runDigital(here)) return false;
        const bool more = dig->nextTime(k);
        if (more && k <= here) continue;
        tEnd = more && k <= horizon ? std::min(target, timeOf(k, target)) : target;
      }
      if (!step(control.on() ? tEnd : stepEnd(*acc, tEnd, result.breakpoint, result.boundStep))) return false;
    }
    return true;
  }

  // Up to `target` where nothing digital reads the analog half: the digital half runs ahead, and the
  // analog half solves at every time where what it reads changed.
  bool digitalFirst(uint64_t horizon) {
    uint64_t k;
    while (!stopRun && dig->nextTime(k) && k <= horizon) {
      // Nothing at a later time changes the solution: what it prints and writes comes first,
      // and a run it ends is over.
      if (k > tickAtOrBefore(*acc) && acts(result) && !finish()) return false;
      if (stopRun) return true;
      dig->runUntil(k);
      if (macroFailed) return false;
      const bool over = dig->finished();
      if (digitalChanged() || over) {  // (LRM 5.10.2: the last point is at the time of $finish)
        const double t = timeOf(k, target);
        if (!(t <= *acc ? solveAgain() : acceptChanged(t))) return false;
      }
      if (over) stopRun = true;
    }
    while (!stopRun && *acc != target)
      if (!walk(target, false) || (!stopRun && *acc != target && !accept(target))) return false;
    return true;
  }

  bool analysisRun() {
    startAnalysis();
    const Observed observed(*this, analysis, times);
    control.begin(stepOptions, chargeSites, times.front(), times.back());
    event = NAN;
    reset = false;
    lastTime = times.front(), nextBreak = nextBound = INFINITY;
    const bool sync = !links.outputs.empty() || !links.probes.empty() || !links.events.empty();
    for (size_t i = 0; i < times.size() && !stopRun; ++i) {
      target = times[i];
      const uint64_t horizon = tickAtOrBefore(target);
      if (!(i == 0 ? firstPoint(horizon, sync) : sync ? inStep(horizon) : digitalFirst(horizon))) return false;
    }
    if (acc && !finish()) return false;
    if (acc) {  // a small-signal analysis around the operating point, with the digital values it has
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
    if (!tb.seeds.empty()) return runUnsupported(err, "directive `//! seed` of a mixed-signal design");
    start();
    if (int s = hold(tb.biases, biases, false); s != kRunOk) return s;
    if (int s = hold(tb.waves, waves, false); s != kRunOk) return s;
    allHeld();
    if (!tb.sweeps.empty()) return runUnsupported(err, "a `//! sweep` of a mixed-signal design");
    times = tb.times.empty() ? std::vector<double>{0.0} : tb.times;
    finalTime = times.back();
    if (int s = controlSteps(); s != kRunOk) return s;
    analysis = tb.analysisSet ? tb.analysis : times.size() >= 2 ? AnalysisKind::Tran : AnalysisKind::Dc;
    // the operating point, then the sweep
    if (analysis == AnalysisKind::Ac && !tb.frequencies.empty()) analysis = AnalysisKind::AcOp;
    if (analysis == AnalysisKind::Noise && !tb.frequencies.empty()) analysis = AnalysisKind::NoiseOp;

    // psweep points: each an analysis of its own (a fresh digital half).
    size_t points = 0;
    if (const int s = countPoints(points); s != kRunOk) return s;
    if (tb.print == TbPrint::Residual) out += "=== " + options.title + " ===\n";
    for (size_t point = 0; point < points && !stopRun; ++point) {
      if (!card(sweptParameters(sweepValues(point)))) return status;
      if (!analysisRun()) return status == kRunOk ? kRunFailed : status;
    }
    if (!stopRun && (!smallSignal().acChecks(lastTime) || !smallSignal().noiseChecks(lastTime))) return status;
    std::string why;
    if (!stopRun && !publishedChecks(device, tb, out, why)) return runUnsupported(err, why);
    return status;
  }
};

}  // namespace

int runMixed(Device& device, AnalogCells& cells, const MixedLinks& links, const Testbench& tb,
             const MixedOptions& options, std::string& out, std::string& err) {
  Mixed m(device, cells, links, tb, options, out, err);
  return m.run();
}

std::string compiledText(std::span<const double> cells, const MixedLinks::Link& l) {
  if (l.cell >= cells.size() || l.length >= cells.size()) return {};
  const auto* p = reinterpret_cast<const char*>(static_cast<uintptr_t>(std::bit_cast<uint64_t>(cells[l.cell])));
  return p ? std::string(p, static_cast<size_t>(cells[l.length])) : std::string();
}
void setCompiledText(std::span<double> cells, const MixedLinks::Link& l, std::string_view text) {
  static std::set<std::string, std::less<>> kept;  // the cells point into it: the texts live as long as the program
  auto it = kept.find(text);
  if (it == kept.end()) it = kept.emplace(text).first;
  if (l.cell >= cells.size() || l.length >= cells.size()) return;
  cells[l.cell] = std::bit_cast<double>(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(it->data())));
  cells[l.length] = static_cast<double>(it->size());
}

}  // namespace vams
