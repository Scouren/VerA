// The reference the kernels of a module are compared with (kernels.cpp).
#pragma once
#include <cmath>
#include <map>

#include "harness.h"
#include "vams/ir/amir_machine.h"

// ---- the node form, from the interpreter ------------------------------------------------------
// What eval_nodes (and an OSDI library) must produce at a point, derived from the
// interpreter's per-contribution results: a contribution I(p, n) <+ v adds +v to node p
// and -v to node n. The resistive part is the value with every ddt() at zero. The
// charge behind a ddt() site is the value of its operand, times the factor with which
// the contribution depends on that ddt(): measured by evaluating once more with that
// ddt() at a large power of two (so that the difference quotient is exact to rounding).
struct NodeReference {
  struct Sum {
    double value = 0.0, scale = 0.0;  // scale: the sum of the terms' magnitudes
    void add(double v) {
      value += v;
      scale += std::fabs(v);
    }
  };
  std::vector<Sum> current, charge;                            // per net
  std::map<std::pair<uint32_t, uint32_t>, Sum> resist, react;  // (row, column) -> dI/dV, dQ/dV
};
NodeReference nodeReference(const AmirModule& m, EvalInput point);

// Whether the text names nets of the module only.
bool netsOnly(const std::string& text, const AmirModule& m);
// What differs between the node form a program printed and the reference; empty: nothing.
std::string compareNodeForm(const NodeReference& ref, const std::string& text, double mfactor,
                            const std::string& which);

// ---- compiled kernels against the reference interpreter --------------------------------------
// The file is built into a shared library with the real driver (with eval_point), loaded
// with dlopen, and every analog module's kernels are called next to AmirMachine::eval at
// the same sequence of points, each side starting from a reset instance:
//   a static point; accepted
//   a transient step, evaluated at two different iterates; the second accepted
//   a second, longer transient step; accepted
//   a static point again
// The points are the test's (or the testbench's) operating point, perturbed by a fixed
// pseudo-random sequence.
//
// eval_point: every element of the residual and the Jacobian must be the same double as
// the interpreter's (or NaN in both): the kernel mirrors the interpreter operation for
// operation, with two differences. An element that is NaN in the interpreter and a number
// in the kernel is counted (nanOnlyInInterpreter), not a failure: the kernel only carries the
// tangents a value can depend on. And where some value of the evaluation is infinite or NaN
// the kernel's element may be NaN alone: the interpreter keeps an infinite slope times a zero
// tangent 0, the kernel does not test for it (CfgFn::scaled).
//
// eval_nodes: the node form says the same thing in another shape. With the charges
// integrated by backward Euler against the accepted point, and the implicit unknowns
// (the derivatives) eliminated, its rows over the nets and branch flows must be the
// interpreter's residual and Jacobian for that step:
//   y* solves  RES_y + (CHG_y - CHG_y,acc) / dt = 0           (y = 0 when dt = 0)
//   residual = RES_x + (CHG_x - CHG_x,acc) / dt                at (x, y*)
//   jacobian = A_xx - A_xy A_yy^-1 A_yx,  A = JR + JQ / dt
// compared with a relative tolerance of 1e-9 of the magnitudes of the terms.
struct MachineComparison {
  uint32_t modules = 0, points = 0, nodeModules = 0;
  uint64_t values = 0, nanOnlyInInterpreter = 0;
  std::vector<std::string> gaps;  // "<module>: <what the kernels cannot compile>"
  std::string failure;            // the first difference
};
MachineComparison kernelVsMachine(Options options, const std::string& evalText, const fs::path& libraryDir);

// The node form of a module from a shared library of its file, as the OSDI host prints it.
std::expected<std::vector<std::pair<std::string, double>>, std::string> nodeFormFromLibrary(
    Options options, const std::string& module, const std::vector<std::string>& words, const fs::path& dir);
