// `vamsc --run model.va`: the reference runner. It executes the testbench the source
// carries in its `//!` lines (run/testbench.h) on the reference interpreter
// (ir/amir_machine.h) and prints the transcript: the model's own display output and,
// unless `//! print none`, the unknowns, the residual and the Jacobian of every point.
//
// It is the oracle, not the product: one instance per module, dense linear algebra, a
// fixed time grid with backward Euler and no error control. A compiled executable is
// checked against what this prints.
//
//   1. Card: parameter defaults, then `//! param`, then --param; ranges are checked.
//   2. Points: the cartesian product of the `sweep` and `psweep` columns, in source
//      order, the last one varying fastest.
//   3. For each point and each time of the grid: the unknowns a directive names are held
//      at their values; with `//! solve` the others are found by Newton's method on the
//      interpreter's residual and Jacobian, otherwise they are 0.
//   4. The step is accepted: the analog operators commit their state.
#pragma once
#include <string>
#include <vector>

#include "vams/driver/compilation.h"

namespace vams {

struct RunOptions {
  std::vector<std::pair<std::string, double>> params;   // --param NAME=VALUE: wins over `//! param`
};

// Exit status of a run.
constexpr int kRunOk = 0, kRunFailed = 1, kRunUsage = 2;
// "This testbench cannot be expressed": a directive or a construct the runner does not
// implement. The suite's harness counts it as a skip, never as a pass.
constexpr int kRunUnsupported = 77;

// Runs the testbench of the compilation's root file. `c` must have been compiled through
// the Lower stage without errors. The transcript is appended to `out`, messages about
// the run itself to `err`.
int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err);

}  // namespace vams
