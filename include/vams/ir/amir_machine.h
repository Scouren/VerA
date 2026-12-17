// AmirMachine: the reference interpreter of AMIR. It defines what a module *does*:
// every op of defs/amir_ops.def, system tasks and their output included, with values and
// their derivatives with respect to the module's unknowns computed together (forward
// mode, one tangent per unknown). It is the oracle: `vamsc --run` solves a testbench on
// it, and compiled kernels are compared with it.
//
// The derivative does not come from the autodiff pass: the machine differentiates as it
// evaluates, so the two can be checked against each other (unittests/test_machine.cpp).
//
// One machine is one instance of a module. Between calls it keeps what the language
// says an instance keeps: the state of the analog operators (the charge under each
// `ddt`). `eval` reads that state and prepares the next; `accept` commits it when the
// simulator has accepted the point.
#pragma once
#include <span>
#include <string>
#include <vector>

#include "vams/ir/amir.h"

namespace vams {

enum class AnalysisKind : uint8_t { Static, Ic, Nodeset, Dc, Tran, Ac, Noise };

// Where the module is evaluated.
struct MachinePoint {
  std::span<const double> x;          // the module's unknowns: net potentials (AmirModule::nets), then branch flows (AmirModule::flows)
  double temperature = 300.15;        // kelvin
  double abstime = 0.0;               // seconds
  // Step from the last accepted point. 0 means a static solve: every `ddt` is 0.
  double dt = 0.0;
  AnalysisKind analysis = AnalysisKind::Dc;
  std::string_view analysisName;      // the name the testbench gave the analysis, if any
  bool initialStep = false;           // first point of the analysis
  bool finalStep = false;             // last point of the analysis
  bool tangents = true;               // compute the Jacobian
  // Legacy interface of `evaluate`: the value of each ddt state is given (the caller
  // differentiates), instead of being formed from the charge history.
  std::span<const double> ddtOverride;
  bool ddtGiven = false;
};

// What one evaluation produced. Rows and columns are the module's unknowns.
struct MachineResult {
  std::vector<double> residual;       // sum of the flows leaving each node through the module
  std::vector<double> jacobian;       // dense, row-major: d residual[row] / d x[col], for this `dt`
  std::string text;                   // $display, $write, $strobe, $monitor output of this evaluation
  std::string debugText;              // $debug output: printed for every iteration (LRM 9.4)
  std::vector<std::string> messages;  // run-time warnings (format/argument mismatch, ...)
  bool finish = false;                // $finish was called
  bool stop = false;                  // $stop was called
  bool fatal = false;                 // $fatal was called
  uint32_t errors = 0;                // number of $error calls
  std::string failure;                // the evaluation could not be completed (step limit, ...)

  // Per-instruction trace, filled when AmirMachine::trace is set (tests, --eval).
  struct Contribution {
    uint32_t inst;
    bool flow;
    uint32_t pos, neg;
    double value;
  };
  struct JacInst {
    uint32_t contribInst, net;
    bool reactive;
    double value;
  };
  std::vector<double> values;
  std::vector<uint8_t> executed;
  std::vector<Contribution> contributions;
  std::vector<JacInst> jacInsts;      // the jac_resist / jac_react instructions the autodiff pass emitted
};

class AmirMachine {
 public:
  AmirMachine(const AmirModule& m, const StringInterner& names);

  // The unknowns: one potential per net, then one flow per AmirModule::flows entry.
  size_t numUnknowns() const { return m_.nets.size() + m_.flows.size(); }
  const AmirModule& module() const { return m_; }

  std::vector<double> params;         // the instance's parameter values (starts as the defaults)
  std::string hierName;               // %m: the instance's hierarchical name (default: the module name)
  bool trace = false;                 // fill the per-instruction part of MachineResult
  uint64_t stepLimit = 200'000'000;   // instructions per evaluation, so a loop that never ends is an error

  void eval(const MachinePoint& p, MachineResult& r);
  // The last evaluated point is a solution of the system: commit the analog operators' state.
  void accept();
  // Forget all state: the instance as it is before the first point of an analysis.
  void reset();

 private:
  struct Impl;
  const AmirModule& m_;
  const StringInterner& names_;
  std::vector<double> val_, tan_;
  std::vector<double> q_, qAccepted_;        // per ddt state: the charge of this evaluation / of the last accepted point
  std::vector<uint8_t> qValid_;              // per ddt state: was it evaluated since the last reset
  std::vector<std::string> strs_;            // string values: constants first, then what was built at run time
  // Flow sources that are read with flow_probe: (pos, neg) -> the flow contributed in the
  // previous pass over the body, and its derivative (see eval).
  struct Probe {
    uint32_t pos, neg;
    double value = 0.0;
    std::vector<double> tangent;
  };
  std::vector<Probe> probes_;
  friend struct Impl;
};

}  // namespace vams
