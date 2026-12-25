// The reference runner: executes a testbench (sim/testbench.h) on a device
// (sim/device.h) and prints the transcript: the model's own display output and, unless
// `//! print none`, the unknowns, the residual and the Jacobian of every point.
//
// It is the oracle, not the product: one instance, and the declared time grid with backward
// Euler unless `//! tolerance` asks for control of the error (step_control.h). `vamsc --run` drives the AMIR
// interpreter through it; an emitted executable can drive its compiled model through
// the very same code, so the two transcripts are comparable byte for byte.
//
//   1. Card: parameter defaults, then `//! param`, then --param; ranges are checked.
//   2. Points: the cartesian product of the `sweep` and `psweep` columns, in source
//      order, the last one varying fastest.
//   3. For each point and each time of the grid: the unknowns a directive names are held
//      at their values; with `//! solve` the others are found by Newton's method on the
//      device's residual and Jacobian, otherwise they are 0.
//   4. The step is accepted: the device commits its state.
//
// Part of `vamssim`: the standard library only.
#pragma once
#include <string>
#include <utility>
#include <vector>

#include "vams/sim/device.h"
#include "vams/sim/run_observer.h"
#include "vams/sim/testbench.h"

namespace vams {

struct RunOptions {
  std::vector<std::pair<std::string, double>> params;   // --param NAME=VALUE: wins over `//! param`
  std::string tolerance;                                // --tolerance=OPERANDS: wins over `//! tolerance` (step_control.h)
  std::string title;                                    // heads the transcript (`=== title ===`): the file stem
  RunObserver* observer = nullptr;                      // sees the run as it happens (the VPI, src/vpi/analog_host.cpp)
  double timeUnit = 1.0, timePrecision = 1.0;           // the module's `timescale, in seconds ($simparam, LRM 9.15)
};

// Exit status of a run.
constexpr int kRunOk = 0, kRunFailed = 1, kRunUsage = 2;
// "This testbench cannot be expressed": a directive or a construct the runner does not
// implement. The suite's harness counts it as a skip, never as a pass.
constexpr int kRunUnsupported = 77;

// Runs `tb` on `device`. The transcript is appended to `out`, messages about the run
// itself to `err`. Returns the exit status.
int runDevice(Device& device, const Testbench& tb, const RunOptions& options, std::string& out, std::string& err);

// The message and the status for something the runner cannot do, in one place.
int runUnsupported(std::string& err, const std::string& what);

// The shortest decimal form that reads back as `v` (what a report names a time or a swept value with).
std::string formatShortest(double v);
std::string sci(double v);   // six decimals and a bare exponent: 1.000000e0, -1.000000e-3
// "t = 1e-09", what a report names in a transient (DevicePoint::reportAt), without the heap.
struct TimeText {
  char text[36];
  uint8_t size = 0;
  void set(double t);
  std::string_view view() const { return {text, size}; }
};

}  // namespace vams
