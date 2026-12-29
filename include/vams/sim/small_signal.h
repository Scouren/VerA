// The small-signal and noise directives of a testbench (`//! frequencies`, `acdyn`, `acstim`,
// `noise`), evaluated at the accepted point by the analog and the mixed-signal runner.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "vams/sim/runner.h"

namespace vams {

struct SmallSignal {
  Device& device;
  const Testbench& tb;
  const RunOptions& options;
  const std::string& module;
  std::span<const DeviceUnknown> unknowns;
  const std::vector<double>& x;      // the accepted point
  const std::vector<uint8_t>& held;  // per unknown: a directive holds it
  std::string& out;
  std::string& err;
  int& status;

  // Each: false when the run ends here (`status` says how).
  bool acSweep(double time);
  bool acChecks(double time);
  bool noiseChecks(double time);
  bool noiseSweep(double time);  // `//! noisesol`

 private:
  int usage(const std::string& what);
  bool smallSignalEval(double time, double f, uint8_t mode, std::vector<double>& jac,
                       AnalysisKind analysis = AnalysisKind::Ac);
  std::vector<size_t> freeUnknowns() const;
  bool index(const std::string& name, size_t& k) const;  // the unknown a directive names
};

}  // namespace vams
