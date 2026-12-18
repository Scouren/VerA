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
#include "vams/sim/format.h"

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
  // Where the run is, for the reports of $finish, $stop and the severity tasks: the time,
  // or during a dc sweep the swept variable and its value (LRM 9.7.1, 9.7.3). Empty: not reported.
  std::string_view reportAt;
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
  std::vector<uint8_t> paramGiven;    // per parameter: was it overridden for this instance ($param_given)
  std::vector<uint8_t> portConnected; // per net: is this port connected ($port_connected); empty = all are
  // $simparam: the simulation parameters the simulator publishes (LRM 9.15, table 9-27).
  std::vector<std::pair<std::string, double>> simparams;
  std::vector<std::pair<std::string, std::string>> simparamStrings;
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
  // Memory variables: the cells as the last accepted point left them, the cells of the
  // evaluation in progress, and the derivative of each of those.
  std::vector<double> memAccepted_, mem_, memTan_;
  // State of an analog operator or event function (one per state slot): what `eval`
  // reads is the accepted copy, what it writes is the next one.
  struct OpState {
    bool valid = false;        // was the site evaluated at an accepted point
    double a = 0.0, b = 0.0;   // the operator's own numbers (idt: the integral; cross: the watched value; ...)
    std::vector<double> hist;  // absdelay: (time, value) pairs; transition: the scheduled ramps
  };
  std::vector<OpState> ops_, opsNext_;
  double tAccepted_ = 0.0, tEval_ = 0.0;
  bool hasAccepted_ = false;
  // Files (LRM 9.5). An evaluation may be repeated or discarded (a Newton iteration), so
  // what the model does to files is part of the instance's state like everything else:
  // the content of every file it touched and its open descriptors, as of the last
  // accepted point and as of the evaluation in progress. `accept` writes what changed to disk.
  struct Files {
    struct Open {
      std::string path;
      size_t pos = 0;
      bool read = false, write = false, eof = false;
      int error = 0;
    };
    std::vector<std::pair<std::string, std::string>> content;   // path -> bytes
    std::vector<std::pair<int64_t, Open>> open;                 // descriptor -> state
    std::vector<std::string> dirty;                             // paths to write on accept
    int64_t nextFd = 3, nextChannel = 1;
    uint64_t randomState = 0x2545F4914F6CDD1Dull;               // $random and its relatives
  };
  Files filesAccepted_, files_;
  std::vector<ScanItem> scanned_;            // what the last $sscanf / $fscanf / $fgets read ($scan$item)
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
