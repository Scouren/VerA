// The small-signal and noise directives of a testbench (`//! frequencies`, `acdyn`, `acstim`,
// `noise`), evaluated at the accepted point by the analog and the mixed-signal runner.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "vams/sim/linear_solve.h"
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
  // Into r.jacobian. The same `r` for every frequency: most of a large matrix stays 0 and is not touched.
  bool smallSignalEval(double time, double f, uint8_t mode, DeviceResult& r, AnalysisKind analysis = AnalysisKind::Ac);
  std::vector<size_t> freeUnknowns() const;
  // The complex system Y (or its transpose) of the free unknowns as a real one of twice the size, kept from frequency
  // to frequency. Few of its elements are ever not 0; only they are written, scanned and solved.
  class RealSystem {
   public:
    // `cells`: Device::smallSignalCells
    RealSystem(size_t unknowns, const std::vector<size_t>& free, bool transposed, std::span<const uint32_t> cells);
    void assemble(const std::vector<double>& jac);  // of smallSignalEval
    void solve(std::span<double> b) { solver_.solve(a_, scan_, b, cells_); }

   private:
    struct Element {
      uint32_t row, column;  // in `free_`
    };
    void findElements(const std::vector<double>& jac);
    void placeElements();
    const std::vector<size_t>& free_;
    const size_t columns_, n_;        // of `jac`, a part: the unknowns and the stimulus; the free unknowns
    const bool transposed_, listed_;  // listed_: elements_ is every one there can be
    std::vector<uint32_t> known_;     // of `jac`, in the rows of free unknowns: what was not 0 at some frequency
    std::vector<Element> elements_;   // of Y: those of `known_`
    std::vector<uint32_t> cells_;     // where they are in a_, ascending
    std::vector<double> a_;           // 2 n x 2 n: [Re -Im; Im Re]
    MatrixScan scan_;
    LinearSolver solver_;
  };
  void withoutOwnNets(std::vector<double>& jac) const;
  struct NoiseRun;
  double noiseDensity(const NoiseRun& run, double f, std::string& lines) const;
  double noiseGain(const NoiseRun& run, const std::vector<size_t>& freeIdx, size_t u) const;
  void noiseVerdict(const TbNoiseSol& s, const std::string& what, double got, double want);
  bool index(const std::string& name, size_t& k) const;  // the unknown a directive names
};

}  // namespace vams
