// The speed gate: counts that do not depend on the machine's load, compared with a file.
//
//   instructions   executed per pipeline stage, on generated sources (sources.h) of every kind of
//                  design: valgrind's callgrind counts them in `vamsc-bench --count`. Skipped, with
//                  a message, without valgrind.
//   scale.*        the same of designs of n and of 4 n parts, from the source to the kernels: at most five times as many.
//   allocations    calls of malloc, calloc and realloc per stage of the same run.
//   osdi           instructions per dc and per transient iterate of each model in <dir>/ir through its OSDI
//                  library: eval and the load_* calls, as a simulator makes them (a child, single-stepped).
//   ir             LLVM instructions per function of the models in <dir>/ir, as the code generator
//                  emits them and after LLVM's passes: the size of the code users get.
//
// The baselines: <dir>/counts-<build type>-<compiler>.txt, <dir>/osdi-<build type>-llvm<version>.txt and <dir>/ir-llvm<version>.txt. A
// configuration without one is skipped with a message. After a change that is meant to cost
// something, `vamsc-bench --write-baseline <dir>` records the new counts: review the diff.
#pragma once
#include <string>

namespace vams::bench {

struct GateOptions {
  std::string dir;               // tests/bench; empty: no gate
  bool write = false;            // record instead of comparing
  double maxRegression = 4.0;    // percent
};

int runGate(const GateOptions& o, const std::string& self);   // exit status: 1 after a regression
int countWorkloads();   // the counted process: prints "<name> <allocations>" per section, and marks the sections for callgrind

}  // namespace vams::bench
