// AmirMachine: the reference interpreter of AMIR. It defines what a module *does*:
// every op of defs/amir_ops.def, system tasks and their output included, with values and
// their derivatives with respect to the module's unknowns computed together (forward
// mode, one tangent per unknown). It is the oracle: `vera --run` solves a testbench on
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
#include <map>
#include <span>
#include <string>
#include <vector>

#include "vams/base/pair_table.h"
#include "vams/ir/amir.h"
#include "vams/sim/context.h"
#include "vams/sim/device.h"
#include "vams/sim/format.h"

namespace vams {

// Where the module is evaluated: a device point (sim/device.h; `x` holds the module's
// unknowns: net potentials in the order of AmirModule::nets, then branch flows in the
// order of AmirModule::flows), plus the legacy interface of `evaluate`.
struct MachinePoint : DevicePoint {
  // The value of each ddt state is given (the caller differentiates), instead of being
  // formed from the charge history.
  std::span<const double> ddtOverride;
  bool ddtGiven = false;
};

// What one evaluation produced: a device result, plus a per-instruction trace.
struct MachineResult : DeviceResult {
  // Filled when AmirMachine::trace is set (tests, --eval).
  struct Contribution {
    uint32_t inst;
    bool flow;
    uint32_t pos, neg;
    double value;
    std::vector<double>
        tangent;  // of a small-signal evaluation: d/d x and d/d stimulus, real parts, then imaginary parts
  };
  struct JacInst {
    uint32_t contribInst, net;
    bool reactive;
    double value;
  };
  std::vector<double> values;
  std::vector<uint8_t> executed;
  std::vector<Contribution> contributions;
  std::vector<JacInst> jacInsts;  // the jac_resist / jac_react instructions the autodiff pass emitted
};

class AmirMachine {
 public:
  AmirMachine(const AmirModule& m, const StringInterner& names);
  ~AmirMachine();
  AmirMachine(const AmirMachine&) = delete;
  AmirMachine& operator=(const AmirMachine&) = delete;

  // The unknowns: one potential per net, then one flow per AmirModule::flows entry.
  size_t numUnknowns() const { return m_.nets.size() + m_.flows.size(); }
  const AmirModule& module() const { return m_; }

  std::vector<double> params;          // the instance's parameter values (starts as the defaults)
  std::vector<uint8_t> paramGiven;     // per parameter: was it overridden for this instance ($param_given)
  std::vector<std::string> paramText;  // per parameter: the value of a string parameter (else unused)
  // Parameter set-up (AmirModule::setup): what the card gives (param_in) and, after a run
  // of a set-up module, which parameters param_check refused.
  std::vector<double> paramIn;
  std::vector<std::string> paramTextIn;
  std::vector<uint32_t> paramRangeFailures;
  double mfactor = 1.0;                // $mfactor: 1 unless the card sets it through an alias
  std::vector<uint8_t> portConnected;  // per net: is this port connected ($port_connected); empty = all are
  // `$analog_initial$` (the guard of `analog initial`, LRM 5.2.1): set by reset() and by a
  // new card (AmirDevice::bind), cleared by accept().
  bool analogInitialPending = true;
  std::string hierName;  // %m: the instance's hierarchical name (default: the module name)
  bool trace = false;    // fill the per-instruction part of MachineResult
  // A noise call (calln white_noise, flicker_noise, noise_table) whose value is 1 in the
  // next evaluations, every other one 0: what each contribution then changes by is its
  // coefficient (AmirDevice::noise).
  uint32_t noiseProbe = 0xffffffffu;
  // The text of a string value (an index into the machine's strings).
  std::string_view stringValue(double handle) const {
    size_t k = static_cast<size_t>(handle);
    return handle >= 0 && k < strs_.size() ? std::string_view(strs_[k]) : std::string_view();
  }
  double stringHandle(std::string_view text) {  // ... and the value of a text
    for (size_t k = 0; k < strs_.size(); ++k)
      if (strs_[k] == text) return static_cast<double>(k);
    strs_.emplace_back(text);
    return static_cast<double>(strs_.size() - 1);
  }
  // LRM 4.2.4, 4.3.2: a math function outside its domain or a modulus by zero fails the
  // evaluation (the `--run` runners set it; the kernel comparisons compare values there).
  bool domainErrors = false;
  uint64_t stepLimit = 200'000'000;  // instructions per evaluation, so a loop that never ends is an error

  // What the system tasks and functions act on (runtime/vams_sim.h): the text printed,
  // files, the random sequence, the simulation parameters ($simparam: vams_ctx_set_simparam).
  vams_ctx& context() { return ctx_; }

  // Memory variables (AmirModule::memory), by cell: as the last accepted point left them,
  // and as the last evaluation left them. The mixed-signal runner (src/mixed) sets the
  // discrete inputs of the analog block in the accepted cells before an evaluation, and
  // reads what the block assigned for the digital half.
  std::span<double> acceptedMemory() { return memAccepted_; }
  std::span<const double> evaluatedMemory() const { return mem_; }

  void eval(const MachinePoint& p, MachineResult& r);
  // The last evaluated point is a solution of the system: commit the analog operators' state.
  void accept();
  bool acceptWaveforms();  // Device::acceptWaveforms
  bool holdsWaveforms() const;
  void keepEvents();  // Device::keepEvents
  bool holdsCrossings() const;
  bool charges(std::span<const ChargeSite> sites, std::span<double> q, std::span<double> slope) const {
    return readCharges(sites, q_.data(), qAccepted_.data(), opsNext_.data(), ops_.data(), q, slope);
  }
  void chargeHistory(std::span<const ChargeSite> sites, std::span<const double> from) {
    writeHistory(sites, from, qAccepted_.data(), ops_.data());
  }
  // Forget all state: the instance as it is before the first point of an analysis.
  void reset();

 private:
  struct Impl;
  const AmirModule& m_;
  const StringInterner& names_;
  std::vector<double> val_, tan_;  // per instruction: its value; its tangent (spanWidth_ columns)
  struct TangentSpan {
    uint32_t lo, hi;  // the columns [lo, hi) of a tangent that may not be zero
  };
  std::vector<TangentSpan> spans_;  // per instruction
  size_t spanWidth_ = 0;
  PairTable flowPairs_;                // the pairs of nets whose branch has a flow unknown ...
  std::vector<uint32_t> flowOfPair_;   // ... and the first such unknown (AmirModule::flows)
  std::vector<uint8_t> qSeen_;         // ... it was evaluated
  bool restart_ = false;               // acceptWaveforms since the last accept
  std::vector<double> q_, qAccepted_;  // per ddt state: the charge of this evaluation / of the last accepted point
  std::vector<uint8_t> qValid_;        // per ddt state: was it evaluated since the last reset
  std::vector<std::string> strs_;      // string values: constants first, then what was built at run time
  // Memory variables: the cells as the last accepted point left them, the cells of the
  // evaluation in progress, and the derivative of each of those.
  std::vector<double> memAccepted_, mem_, memTan_;
  // State of an analog operator or event function (one per state slot): what `eval`
  // reads is the accepted copy, what it writes is the next one (runtime/vams_sim.h).
  std::vector<vams_op_state> ops_, opsNext_;
  double tAccepted_ = 0.0, tEval_ = 0.0;
  bool hasAccepted_ = false;
  vams_ctx ctx_;  // text, files, random sequence, simulation parameters
  // Flow sources that are read with flow_probe: (pos, neg) -> the flow contributed in the
  // previous pass over the body, and its derivative (see eval).
  struct Probe {
    uint32_t pos, neg;
    uint32_t key = kNone32;  // a keyed branch (AmirModule::keyed), else the branch of the nets
    double value = 0.0;
    std::vector<double> tangent;
  };
  std::vector<Probe> probes_;
  // Per branch-flow unknown: what was contributed to the branch in this pass. Contributions
  // of one kind add up; a contribution of the other kind discards them (LRM 5.6.1.3).
  struct BranchSum {
    uint8_t mode = 0;  // 0 nothing yet, 1 flow, 2 potential, 3 indirect
    double value = 0.0;
    std::vector<double> tangent;  // empty while mode is 0
  };
  std::vector<BranchSum> branch_;
  // Temporaries of one call, kept for their memory: the cells of its arguments, their values, the derivatives by them.
  std::vector<uint32_t> callCells_;
  struct SystfResult {              // the last call of a VPI application's system task or function
    std::vector<double> outs, tan;  // tan: a row of the tangent per output
  };
  std::map<uint32_t, SystfResult> systf_;  // by site
  std::vector<double> callArgs_, callPartials_;
  friend struct Impl;
};

}  // namespace vams
