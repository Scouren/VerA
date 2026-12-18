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
#pragma once
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vams {

enum class AnalysisKind : uint8_t { Static, Ic, Nodeset, Dc, Tran, Ac, Noise };

// One unknown of the instance's system of equations, and the equation with the same index.
struct DeviceUnknown {
  enum Kind : uint8_t {
    Potential,   // the potential of net `pos`; its equation: the flows leaving the node sum to 0
    Flow,        // the flow of branch (pos, neg); its equation is the branch's own
  } kind = Potential;
  std::string name;       // as printed: "a", "I(a,b)"
  std::string pos, neg;   // net names; neg is empty for a branch to ground, and for a potential
  double abstol = 0.0;    // absolute tolerance of the unknown (its nature's abstol)
};

struct DeviceParam {
  enum Type : uint8_t { Real, Integer, String } type = Real;
  std::string name;
};

// A parameter value given from outside (an instance line, `//! param`, --param).
struct ParamSetting {
  std::string name;
  double value = 0.0;
};

// $simparam / $simparam$str: what the simulator publishes (LRM 9.15, table 9-27).
struct SimParam {
  std::string name;
  bool isString = false;
  double value = 0.0;
  std::string text;
};

// Where the instance is evaluated.
struct DevicePoint {
  std::span<const double> x;          // one value per unknown, in the order of Device::unknowns()
  double temperature = 300.15;        // kelvin
  double abstime = 0.0;               // seconds
  double dt = 0.0;                    // step from the last accepted point; 0: a static solve (every ddt is 0)
  AnalysisKind analysis = AnalysisKind::Dc;
  std::string_view analysisName;      // the name the testbench gave the analysis, if any
  bool initialStep = false;           // first point of the analysis
  bool finalStep = false;             // last point of the analysis
  bool tangents = true;               // compute the Jacobian
  int iteration = 0;                  // Newton iteration, from 1 ($simparam("iteration"))
  // Where the run is, for the reports of $finish, $stop and the severity tasks: the time,
  // or in a dc sweep the swept variable and its value (LRM 9.7). Empty: not reported.
  std::string_view reportAt;
};

// What one evaluation produced. Rows and columns are the unknowns.
struct DeviceResult {
  std::vector<double> residual;       // per equation: 0 at a solution
  std::vector<double> jacobian;       // dense, row-major: d residual[row] / d x[col], for this `dt`; empty without tangents
  std::string text;                   // $display, $write, $strobe, $monitor output of this evaluation
  std::string debugText;              // $debug output: printed for every iteration (LRM 9.4)
  std::vector<std::string> messages;  // run-time warnings (format/argument mismatch, ...)
  bool finish = false;                // $finish was called
  bool stop = false;                  // $stop was called
  bool fatal = false;                 // $fatal was called
  bool discontinuity = false;         // $discontinuity was called
  uint32_t errors = 0;                // number of $error calls
  double boundStep = INFINITY;        // the smallest $bound_step of this evaluation
  std::string failure;                // not empty: the evaluation could not be completed, and why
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
  // worded as the compiler words it.
  virtual bool bind(std::span<const ParamSetting> settings, std::string& report) = 0;
  virtual void setSimParams(std::span<const SimParam> table) = 0;

  virtual void eval(const DevicePoint& point, DeviceResult& result) = 0;
  // The last evaluated point is a solution: analog operators, variables that keep their
  // value and files commit what that evaluation did.
  virtual void accept() = 0;
  // Forget all state: the instance as it is before the first point of an analysis.
  virtual void reset() = 0;
};

}  // namespace vams
