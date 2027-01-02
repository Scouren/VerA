// The device interface: what a simulator needs from one instance of a module, and
// nothing about how the instance is executed. The reference runner (sim/runner.h) drives
// a Device; behind it is either the AMIR interpreter (the compiler's adapter,
// run/amir_device.h) or code the back end compiled (its adapter over the kernel's C
// entry points). The same runner, the same transcript.
//
// Part of `vamssim`: the standard library only, no compiler headers.
//
// Life of a device:
//   bind(settings)            once per card: parameter values, range checks
//   setSimParams(...)         what $simparam may ask for
//   reset()                   before the first point of an analysis
//   repeat per point:
//     eval(point, result)     any number of times (Newton iterations, rejected steps)
//     accept()                the last evaluation is the solution: commit its state
// A point that is not accepted leaves no trace: the next eval starts again from the
// state of the last accepted point (that is how a step is rejected).
// What the device asks of the simulator comes back in DeviceResult: $finish/$stop/$fatal,
// $discontinuity, $bound_step, retryAt (an event inside the step), breakpoint, limited.
#pragma once
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/charge_site.h"

namespace vams {

// AcOp: the operating point of an ac analysis (analysis("ac") and analysis("static") are
// true, ac_stim is 0); the order is vams_analysis's (runtime/vams_sim.h).
enum class AnalysisKind : uint8_t { Static, Ic, Nodeset, Dc, Tran, Ac, Noise, AcOp, NoiseOp };

// One unknown of the instance's system of equations, and the equation with the same index.
struct DeviceUnknown {
  enum Kind : uint8_t {
    Potential,  // the potential of net `pos`; its equation: the flows leaving the node sum to 0
    Flow,       // the flow of branch (pos, neg); its equation is the branch's own
  } kind = Potential;
  std::string name;      // as printed: "a", "I(a,b)"
  std::string pos, neg;  // net names; neg is empty for a branch to ground, and for a potential
  // absolute tolerance of the unknown (its nature's abstol); infinite: a net without a potential (no equation)
  double abstol = 0.0;
  bool hasNodeset = false;
  double nodeset = 0.0;  // where Newton's method starts from, if hasNodeset (else 0)
};

// A parameter of the device. `value`, `text` and `given` describe the card of the last
// successful bind (before the first: the defaults).
struct DeviceParam {
  enum Type : uint8_t { Real, Integer, String } type = Real;
  std::string name;
  double defaultValue = 0.0;  // Real, Integer: the default for the default card
  std::string defaultText;    // String: the default
  double value = 0.0;
  std::string text;
  bool given = false;   // set by the card ($param_given)
  bool local = false;   // a localparam: nothing outside gives it a value (LRM 3.4.5)
  std::string aliasOf;  // `aliasparam`: this name sets that parameter (or `$mfactor`); not a parameter itself
};

// A parameter value given from outside (an instance line, `//! param`, --param).
struct ParamSetting {
  std::string name;
  double value = 0.0;
  bool isString = false;  // then `text` is the value
  std::string text;
};

// $simparam / $simparam$str: what the simulator publishes (LRM 9.15, table 9-27).
struct SimParam {
  std::string name;
  bool isString = false;
  double value = 0.0;
  std::string text;
};

// The names the runners publish to $simparam / $simparam$str, with their values: the one
// list both runners build their tables from (publishedSimParams, sim/testbench.h) and sema
// consults, where `$simparam("name", default)` of a name not in it is the default, a
// constant (LRM 9.15). "iteration" is the step's own (sys_tasks.cpp), not an option.
struct PublishedSimParam {
  enum Kind : uint8_t { Number, TimeUnit, TimePrecision, Cwd, ModuleName };
  std::string_view name;
  Kind kind = Number;
  double value = 0.0;  // Number
};
inline constexpr PublishedSimParam kPublishedSimParams[] = {
    {"gdev", PublishedSimParam::Number, 0.0},
    {"gmin", PublishedSimParam::Number, 1e-12},
    {"imax", PublishedSimParam::Number, 1.0},
    {"imelt", PublishedSimParam::Number, 1.0},
    {"scale", PublishedSimParam::Number, 1.0},
    {"shrink", PublishedSimParam::Number, 0.0},
    {"reltol", PublishedSimParam::Number, 1e-3},
    {"simulatorSubversion", PublishedSimParam::Number, 0.0},
    {"simulatorVersion", PublishedSimParam::Number, 0.1},
    {"sourceScaleFactor", PublishedSimParam::Number, 1.0},
    {"tnom", PublishedSimParam::Number, 27.0},
    {"timeUnit", PublishedSimParam::TimeUnit, 0.0},
    {"timePrecision", PublishedSimParam::TimePrecision, 0.0},
    {"cwd", PublishedSimParam::Cwd, 0.0},
    {"module", PublishedSimParam::ModuleName, 0.0},
    {"instance", PublishedSimParam::ModuleName, 0.0},
    {"path", PublishedSimParam::ModuleName, 0.0},
};
// The parameter of a module that holds what `$simparam("tnom")` gives a parameter's default: `$simparam.tnom`.
inline constexpr std::string_view kSimParamPrefix = "$simparam.";
constexpr bool isPublishedSimParam(std::string_view name) {
  for (const PublishedSimParam& p : kPublishedSimParams)
    if (p.name == name) return true;
  return false;
}

// Where the instance is evaluated.
struct DevicePoint {
  std::span<const double> x;    // one value per unknown, in the order of Device::unknowns()
  double temperature = 300.15;  // kelvin
  double abstime = 0.0;         // seconds
  double dt = 0.0;              // step from the last accepted point; 0: a static solve (every ddt is 0)
  AnalysisKind analysis = AnalysisKind::Dc;
  std::string_view analysisName;  // the name the testbench gave the analysis, if any
  bool initialStep = false;       // first point of the analysis
  bool finalStep = false;         // last point of the analysis
  bool tangents = true;           // compute the Jacobian
  int iteration = 0;              // Newton iteration, from 1 ($simparam("iteration"))
  // Where the run is, for the reports of $finish, $stop and the severity tasks: the time,
  // or in a dc sweep the swept variable and its value (LRM 9.7): "drive = 1.375", empty: not reported.
  double reportTime = std::numeric_limits<double>::quiet_NaN();  // not NaN: the time, written when a report is
  std::string_view reportAt;
  // Small signal (analysis Ac, with tangents): 1 asks for the admittance at frequency `freq`
  // (hertz) around this point, 2 for its static part only (every ddt, idt, absdelay,
  // laplace_* and zi_* contributing 0). DeviceResult::jacobian then has 2 * (n + 1) columns
  // per row (n unknowns): d residual / d x[0..n) and d residual / d stimulus (the ac_stim
  // phasors mag e^(j phase), in column n), real parts, then the imaginary parts in the same
  // order. The residual and the text are those of the operating point.
  uint8_t smallSignal = 0;
  double freq = 0.0;
  // Step control (Device::chargeSites): what ddt and idt integrate over (0: dt), and the time tolerance of an
  // event function that names none (0: such an event is not located).
  double dtInt = 0.0;
  double eventTol = 0.0;
  bool afresh = false;  // vams_step.afresh
};

// What one evaluation produced. Rows and columns are the unknowns.
struct DeviceResult {
  std::vector<double> residual;  // per equation: 0 at a solution
  // dense, row-major: d residual[row] / d x[col], for this `dt`; empty without tangents
  std::vector<double> jacobian;
  // The device that left `jacobian` as it is; it may clear only what it wrote. Whoever else changes it clears it whole.
  const class Device* jacobianOf = nullptr;
  std::string text;                   // $display, $write, $strobe, $monitor output of this evaluation
  std::string debugText;              // $debug output: printed for every iteration (LRM 9.4)
  std::vector<std::string> messages;  // run-time warnings (format/argument mismatch, ...)
  bool finish = false;                // $finish was called
  bool initialFinish = false;         // ... in an analog initial block: no simulation follows (LRM 9.7.1)
  bool stop = false;                  // $stop was called
  // `failure` is a function outside its domain: an error if this is a solution (LRM 4.2.4, 4.3.2)
  bool outsideDomain = false;
  // a discrete value with x or z bits was used (LRM 7.3.2): an error if this is a solution
  bool unknownRead = false;
  bool fatal = false;  // $fatal was called
  int fatalCode = 1;   // ... its finish number as the run's exit status (1, or 2 for $fatal(2, ...))
  // ... the line it printed (shown when it ends the run at an iteration that is no solution)
  std::string fatalText;
  bool discontinuity = false;   // $discontinuity was called
  uint32_t errors = 0;          // number of $error calls
  double boundStep = INFINITY;  // the smallest $bound_step of this evaluation
  // Time control. Both concern a transient step (dt > 0) and are read once the point is solved.
  //   retryAt      finite: an event lies inside the step (a `cross` with its own tolerances
  //                found it late). The point must not be accepted; the simulator solves and
  //                accepts a point at retryAt (last accepted time < retryAt < abstime)
  //                first, then solves this time again from there.
  //   breakpoint   the earliest time after abstime at which the device changes course (a
  //                `timer` event, a corner of a `transition` ramp); +inf: none. A simulator
  //                with its own time steps should place a point there.
  double retryAt = NAN;
  double breakpoint = INFINITY;
  // $limit: an argument was limited at this evaluation, so this iterate is not a solution
  // even if the Newton update is within tolerance.
  bool limited = false;
  // $discontinuity with a negative degree: this iterate is not a solution either.
  bool vetoed = false;
  std::string failure;  // not empty: the evaluation could not be completed, and why
};

// One noise generator of the device at an operating point (VerA 0.23's export form): a source
// (a noise call site, numbered in source order) feeding one branch with coefficient `coeff`.
// A flow contribution's generator is on (pos, neg); a potential contribution's on the
// branch's flow unknown ("flow(pos,neg)", row == col). Densities are coeff^2 times the
// source's: white = coeff^2 pwr, flicker = coeff^2 pwr / f^ef.
struct NoiseGen {
  std::string kind;  // thermal (white_noise), flicker (flicker_noise), table (noise_table)
  std::string row, col;
  uint32_t source = 0;
  std::string name;
  double coeff = 0.0, white = 0.0, flicker = 0.0, ef = 0.0;
  // kind table: the (frequency, density) points, sorted, times coeff^2; interpolated
  // linearly (noise_table) or as log density over log frequency (noise_table_log), and held
  // at the end values outside them.
  std::vector<std::pair<double, double>> points;
  bool logTable = false;
};
// An unknown as VerA 0.23 exports it with a generator (vams/ir/noise.h): Z and two hex digits for anything but [A-Za-z0-9_].
std::string exportedName(const std::string& name);

// One declaration's `desc` / `units` as the device publishes them for a host's help and
// operating-point reports (LRM 2.9.2, 3.2.1, 3.4.3, 3.6.3.1): kind is parameter, variable
// or net; a field the declaration lacks is empty and `has*` false.
struct DeclMeta {
  std::string kind, name, desc, units;
  bool hasDesc = false, hasUnits = false;
};

class Device {
 public:
  virtual ~Device() = default;

  virtual std::string_view moduleName() const = 0;
  virtual std::span<const DeviceUnknown> unknowns() const = 0;
  virtual std::span<const DeviceParam> params() const = 0;

  // The card: every parameter takes its default, then `settings` in order (a later one
  // wins); defaults that depend on other parameters are evaluated again; ranges are
  // checked. Every name in `settings` is a parameter of the device (the caller checks).
  // Returns false if a value is not allowed; `report` then holds one line per problem,
  // worded as the compiler words it. On success params() describes the new card.
  virtual bool bind(std::span<const ParamSetting> settings, std::string& report) = 0;
  virtual void setSimParams(std::span<const SimParam> table) = 0;

  virtual void eval(const DevicePoint& point, DeviceResult& result) = 0;
  // The elements of DeviceResult::jacobian that can differ from 0, ascending; empty: every one can.
  virtual std::span<const uint32_t> jacobianCells() const { return {}; }
  virtual std::span<const uint32_t> smallSignalCells() const { return {}; }  // ... with DevicePoint::smallSignal
  // The last evaluated point is a solution: analog operators, variables that keep their
  // value and files commit what that evaluation did.
  virtual void accept() = 0;
  // A discontinuity right after the time of the last evaluation, a solution: it is the left limit
  // (LRM 8.4.5). What integrates or remembers a waveform (ddt, idt, absdelay, transition, slew,
  // laplace_*, last_crossing) takes its state from it; nothing else is committed (events, variables, files, text).
  // The time of the discontinuity is then evaluated with `dt` the short step from there, and accepted. False, and
  // nothing done: the device cannot. `holdsWaveforms`: it has something of the kind.
  virtual bool acceptWaveforms() { return false; }
  virtual bool holdsWaveforms() const { return false; }
  // The last evaluation is a solution, and the same time is solved again, for the digital half has answered: the events
  // (cross, above, timer, absdelta) that came to be in it stay events in every evaluation until `accept`.
  // `holdsCrossings`: it has an event that the solution just before such a time may be the only one to see.
  virtual void keepEvents() {}
  virtual bool holdsCrossings() const { return false; }
  // For a runner that controls its steps (step_control.h): what the device integrates over time, the
  // same list for its life; the values and slopes the last evaluation gave them (readCharges); and the
  // values the next evaluations integrate from, in the place of the accepted ones. False with `why`:
  // the device integrates something it cannot list.
  virtual bool chargeSites(std::vector<ChargeSite>& out, std::string& why) const {
    return (void)out, why = "what this device integrates over time", false;
  }
  virtual bool charges(std::span<double> q, std::span<double> slope) const { return (void)q, (void)slope, false; }
  virtual void chargeHistory(std::span<const double> from) { (void)from; }
  // Forget all state: the instance as it is before the first point of an analysis.
  virtual void reset() = 0;
  // The noise generators at the point (no state is committed). False with `why` if the
  // device cannot say (the runner then cannot check `//! noise`).
  virtual bool noise(const DevicePoint& point, std::vector<NoiseGen>& out, std::string& why) {
    (void)point, (void)out;
    why = "noise generators of this device";
    return false;
  }
  // The absolute tolerance the device publishes for `name` (LRM 3.6.1.2): an unknown, by
  // its printed name; a device may publish others (AmirDevice: `ddt$k`, LRM 4.5.3). False
  // if it publishes none under that name; `out` NaN when it publishes no value for it.
  virtual bool abstolOf(std::string_view name, double& out) const {
    for (const DeviceUnknown& u : unknowns())
      if (u.name == name) return out = u.abstol, true;
    return false;
  }
  // The model calls $limit (LRM 9.17.3). The runners apply no limiting: every such call returns its access function.
  virtual bool callsLimit() const { return false; }
  // What a device that limits its unknowns (--emit=core, ir/limit_plan.h) makes of the iterate `now` after the point `before`; where it
  // begins a cold start, and which unknowns it sets for that. False with `why` if the device cannot say.
  virtual bool limit(const DevicePoint& before, std::span<const double> now, std::vector<double>& to,
                     std::string& why) {
    (void)before, (void)now, (void)to;
    why = "the limits of this device";
    return false;
  }
  virtual bool seed(const DevicePoint& point, std::vector<double>& to, std::vector<uint8_t>& set, std::string& why) {
    (void)point, (void)to, (void)set;
    why = "the cold start of this device";
    return false;
  }
  // The rows of declMeta, in publication order. False with `why` if the device cannot say.
  virtual bool declMeta(std::vector<DeclMeta>& out, std::string& why) const {
    (void)out;
    why = "the descriptions of this device's declarations";
    return false;
  }
};

}  // namespace vams
