// What the two testbench runners share (runner.cpp: an analog device; mixed_runner.cpp: a
// device and a digital half): the unknowns a testbench names, the card, one evaluation,
// Newton's method, and the printed point. A plain base, without virtual functions. Start reading at `solve`.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <limits>
#include <vector>

#include "vams/sim/device.h"
#include "vams/sim/filters.h"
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
  bool resolve(const TbUnknown& u, size_t& index, double& sign, std::string& why) const;

  // The unknowns that directives hold, with their bindings. A status other than kRunOk ends the run.
  // portFlows: the runner can hold the flow of a port.
  struct Held {
    size_t index;
    double sign;
    const TbBinding* binding;
  };
  int hold(const std::vector<TbBinding>& from, std::vector<Held>& to, bool portFlows);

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
  void applyWaves(double t);
  // Does a wave change its slope at this declared time?
  bool waveCorner(double t);
  // Where the step from the accepted point (at `from`) towards `to` ends: at the breakpoint the
  // point asked for (a timer's time, a corner of `transition`: LRM 5.10.3.3, 4.5.8), and no longer than
  // its $bound_step, or than the shortest step there is where that is longer (LRM 9.17.2).
  double stepEnd(double from, double to, double breakpoint, double bound) const;

  // The operating points are the cartesian product of the sweep columns, the last one fastest: how many (a status other
  // than kRunOk ends the run), the values of one by column, and those of them that are the card's.
  int countPoints(size_t& points);
  std::vector<double> sweepValues(size_t point) const;
  std::vector<std::pair<std::string, double>> sweptParameters(const std::vector<double>& values) const;
  // Parameter values: defaults, then `//! param`, then the current psweep values, then --param.
  bool card(const std::vector<std::pair<std::string, double>>& psweep);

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
    double reportTime = std::numeric_limits<double>::quiet_NaN();  // on a time grid: `time` (DevicePoint::reportTime)
    void moveTo(double t) {                                        // the same point at another time
      time = t;
      if (!std::isnan(reportTime)) reportTime = t;
    }
    void since(double d) { dt = step = d; }
  };
  std::string swept;  // what a report names in a dc sweep: "drive = 1.375", else empty

  [[gnu::always_inline]] void evalAt(const PointInfo& pi, DeviceResult& r) {
    const DevicePoint p{.x = x,
                        .temperature = tb.temperature,
                        .abstime = pi.time,
                        .dt = pi.step,
                        .analysis = pi.analysis,
                        .analysisName = tb.analysisName,
                        .initialStep = pi.initialStep,
                        .finalStep = pi.finalStep,
                        .tangents = true,
                        .iteration = pi.iteration,
                        .reportTime = pi.reportTime,
                        .reportAt = swept,
                        .dtInt = pi.integral,
                        .eventTol = pi.eventTol,
                        .afresh = pi.afresh};
    if (shunt > 0.0) [[unlikely]]
      r.jacobian.clear();  // the shunts are in elements that the device may not know
    device.eval(p, r);
    if (shunt > 0.0) [[unlikely]]
      addShunt(r);
  }

  // While an operating point is approached (gminSteps, pseudoTransient): a conductance from every node
  // to `shuntRef`. No solution has one.
  double shunt = 0.0;
  std::vector<double> shuntRef;
  std::span<const uint32_t> jacobianCells() const {
    return shunt > 0.0 ? std::span<const uint32_t>() : device.jacobianCells();
  }
  void addShunt(DeviceResult& r) {
    for (uint32_t i : freeIdx)
      if (unknowns[i].kind == DeviceUnknown::Potential && !std::isinf(unknowns[i].abstol)) {
        r.residual[i] += shunt * (x[i] - shuntRef[i]);
        r.jacobian[i * unknowns.size() + i] += shunt;
      }
  }

  double residualNorm(const DeviceResult& r) const {  // of the free rows
    double m = 0.0;
    for (size_t i : freeIdx) m = std::max(m, std::fabs(r.residual[i]));
    return m;
  }
  static bool finite(const std::vector<double>& v) {
    double sum = 0.0;  // inf - inf and nan are not 0
    for (double d : v) sum += d - d;
    return sum == 0.0;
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

  // The equations hold, not only the last step was small (LRM 8.3.3): what a free row is off by is explained by errors
  // of the unknowns within their tolerances. Where the Jacobian vanishes (a saturated tanh) the step is 0 or endless and
  // says nothing. The equation of an unknown without a potential is no equation.
  size_t unsatisfied = 0;  // the row that is not
  bool satisfied(const DeviceResult& r);
  // The device is linear: its derivatives elsewhere are those of `r`. Only then does an equation that
  // contradicts the others at an iterate do so everywhere.
  bool linear(PointInfo& pi, const DeviceResult& r);

  int iterations = 0;  // $simparam("iteration") (LRM 9.15, table 9-27), counted on from here
  // The unknowns no directive holds. Without `//! solve` only the nets sema has added: a testbench cannot give those.
  std::vector<uint32_t> freeIdx;
  std::vector<double> freeTol;  // their abstol: infinite for one without a potential
  std::vector<double> b;        // the Newton step
  std::vector<double> good;     // the last iterate with a usable residual
  LinearSolver solver;
  void allHeld() {  // once the directives that hold unknowns are read
    freeIdx.clear();
    for (uint32_t i = 0; i < x.size(); ++i)
      if (!fixed[i] && (tb.solve || sim::isOwnNet(unknowns[i].name))) freeIdx.push_back(i);
    selectFree();
  }
  void selectFree() {
    b.resize(freeIdx.size());
    freeTol.clear();
    for (uint32_t i : freeIdx) freeTol.push_back(unknowns[i].abstol);
    solver.select(freeIdx, x.size());
  }
  // At an operating point without a solution: a filter with a pole at DC and no loop around it has no level the
  // equations decide (LRM 4.5.11 leaves it open), and no argument to give it one: it starts at 0. Those `r` shows are
  // taken out of `freeIdx`; false: none.
  bool holdOpenLevels(const DeviceResult& r);
  // `solve`; false, with the message printed, if there is no solution.
  bool newton(PointInfo& pi, DeviceResult& r);
  double stepTol = 1e-12;  // of Newton's last step, relative to the unknown
  // No: `trouble` says why; Failed: the run ends (status set, the message printed)
  enum class Found : uint8_t { Yes, No, Failed };
  std::string trouble;
  // The solution at a point: Newton's method on the unknowns that no directive holds, and for an operating point it does
  // not find the two ways below. `r` is the evaluation at the solution. $fatal at an iterate ends the run, a solution or
  // not (LRM 9.7.3).
  Found solve(PointInfo& pi, DeviceResult& r);
  Found solveFree(PointInfo& pi, DeviceResult& r);  // there are free unknowns
  Found evaluate(PointInfo& pi, DeviceResult& r);   // there are none

  // An operating point that Newton's method does not find from where it starts: two ways to come
  // near it, each a sequence of circuits it does solve. True: `x` is where the last of them ended.
  // The answer is Newton's on the circuit itself, from there.
  std::vector<double> guess;
  // A conductance from every node to ground, made smaller from solution to solution.
  bool gminSteps(PointInfo& pi, DeviceResult& r);
  // The transient of the circuit with 1 uF at every node, backward Euler with growing steps, until nothing moves.
  bool pseudoTransient(PointInfo& pi, DeviceResult& r);

  // Newton's method from `x`.
  Found iterate(PointInfo& pi, DeviceResult& r, int maxIterations);
  // Its steps: an evaluation at `x`, or nearer to the last good iterate where it is not acceptable; the update of `x`.
  Found evaluateIterate(PointInfo& pi, DeviceResult& r, bool first);
  struct Update {
    bool small = true;  // within the tolerances
    Contradiction left;
  };
  // `last`: no more steps are tried, and `worst` is the unknown that this one moves most, against the tolerances.
  Update update(const DeviceResult& r, bool last);
  size_t worst = 0;
  void findWorst();
  MatrixScan scan;        // of the last good iterate's Jacobian
  double goodNorm = 0.0;  // ... and its residual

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
  void writeEquations(const DeviceResult& r);

  // ---- step control ---------------------------------------------------------------------------
  // The step controller, where the testbench or the command line asks for one. A status other than kRunOk ends the run.
  StepControl control;
  StepOptions stepOptions;
  std::vector<ChargeSite> chargeSites;
  int controlSteps();
  // The last accepted point: its time, what it asked for (stepEnd), and under step control its unknowns and those of
  // the point before.
  double lastTime = 0.0, nextBreak = INFINITY, nextBound = INFINITY;
  std::vector<double> xLast, xBefore;
  double timeBefore = 0.0;
  double event = NAN;  // where the next point must be: an event was located there

  double nextStop(double end) const { return nextBreak > lastTime + 1e-12 * end && nextBreak < end ? nextBreak : end; }
  // After a discontinuity: the charges and slopes just behind it, from solutions that are no points of
  // the run (StepControl::startShort). They leave no trace, as every evaluation that is not accepted.
  bool startAfresh(const PointInfo& to, DeviceResult& r);
  // How the step to `pi` forms its derivatives, and where Newton's method starts.
  void formStep(PointInfo& pi);
  void dropPoint() {
    x = xLast;
    event = NAN;
  }
  bool shorterStep(const PointInfo& pi);
  void acceptStep(double t, bool restart);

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
