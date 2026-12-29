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
  void withoutOwnNets(std::vector<double>& jac) const;
  static void assemble(const std::vector<double>& jac, const std::vector<size_t>& freeIdx, size_t N, bool transposed,
                       std::vector<double>& a);
  struct NoiseRun;
  double noiseDensity(const NoiseRun& run, double f, std::string& lines) const;
  double noiseGain(const NoiseRun& run, const std::vector<size_t>& freeIdx, size_t u) const;
  void noiseVerdict(const TbNoiseSol& s, const std::string& what, double got, double want);
  bool index(const std::string& name, size_t& k) const;  // the unknown a directive names
};

}  // namespace vams
