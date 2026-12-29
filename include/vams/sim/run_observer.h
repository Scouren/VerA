// What a client can see of an analog run while it happens (the reference runner,
// sim/runner.h): the start of the analysis, every accepted point, the end. The VPI's
// analog callbacks (Verilog-AMS 12.31.3; src/vpi/analog_host.cpp) are one such client.
//
// Part of `vamssim`: the standard library only.
#pragma once
#include <span>
#include <string>
#include <vector>

#include "vams/sim/device.h"

namespace vams {

struct RunObserver {
  virtual ~RunObserver() = default;
  // Before the first point. `times` is the grid the runner will step through; an observer
  // may insert later times into it (in order) at any point, to force solutions there.
  virtual void begin(const std::string& module, std::span<const DeviceUnknown> unknowns, AnalysisKind analysis,
                     std::vector<double>& times) {
    (void)module, (void)unknowns, (void)analysis, (void)times;
  }
  // A point was solved and accepted: its time, its step, and the unknowns.
  virtual void accepted(double time, double dt, AnalysisKind analysis, bool initialStep, bool finalStep,
                        const std::vector<double>& x) {
    (void)time, (void)dt, (void)analysis, (void)initialStep, (void)finalStep, (void)x;
  }
  // A point was solved and is about to be accepted (Verilog-AMS 12.31.3 acbConvergenceTest):
  // 0 accepts it, 1 rejects it (the runner backs up: it solves a point halfway into the
  // step first), 2 solves the same point again (12.36 vpiTransientFailConverge). `x` is
  // the solution; `contributions` of the device are those of this solve.
  virtual int converged(double time, double dt, AnalysisKind analysis, const std::vector<double>& x) {
    (void)time, (void)dt, (void)analysis, (void)x;
    return 0;
  }
  // An ac analysis (`//! analysis ac` with `//! frequencies`): the small-signal solution at
  // `freq` around the operating point just accepted, per unknown its real and imaginary part.
  virtual void smallSignal(double freq, const std::vector<double>& re, const std::vector<double>& im) {
    (void)freq, (void)re, (void)im;
  }
  // Before an analysis of a testbench that has `//! frequencies`: the first and the last.
  virtual void frequencies(double first, double last) { (void)first, (void)last; }
  virtual bool stopRequested() { return false; }  // the run ends after the current point
  virtual void end() {}
};

}  // namespace vams
