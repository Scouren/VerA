// The step controller (vams/sim/step_control.h) on its own: circuits of one and two charges, solved here.
#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

#include "helpers.h"
#include "vams/sim/step_control.h"

using namespace vams;

namespace {

struct Run {
  uint32_t points = 0, refused = 0;
  double worst = 0.0;  // error against `exact`
};
// solve(t, he, q*, q): the charges of the circuit at t.
Run transient(const StepOptions& o, size_t charges, double end,
              const std::function<void(double, double, std::span<const double>, std::span<double>)>& solve,
              const std::function<double(std::span<const double>, double)>& errorAt, std::vector<double> stops = {}) {
  std::vector<ChargeSite> sites;
  for (uint32_t k = 0; k < charges; ++k) sites.push_back(ChargeSite{ChargeSite::Charge, k, 1e-12});
  StepControl c;
  c.begin(o, sites, 0.0, end);
  Run run;
  auto read = [&] {
    std::ranges::fill(c.slope(), NAN), c.solved();
  };
  std::ranges::fill(c.charge(), 0.0);
  read();
  c.accept(0.0);
  c.restart();
  stops.push_back(end);
  double t = 0.0;
  for (double stop : stops) {
    c.restart();
    while (t < stop) {
      if (c.fresh()) {
        c.startShort(t, stop, INFINITY);
        do {
          const double he = c.formShort();
          solve(t + c.after(), he, c.history(), c.charge());
          read();
        } while (!c.settled());
      }
      const double next = c.propose(t, stop, INFINITY), he = c.form(next - t);
      solve(next, he, c.history(), c.charge());
      read();
      if (!c.judge()) {
        ++run.refused;
        continue;
      }
      run.worst = std::max(run.worst, errorAt(c.charge(), next));
      c.accept(t = next);
      ++run.points;
    }
  }
  return run;
}

StepOptions options(double reltol, StepOptions::Method m = StepOptions::Trap) {
  StepOptions o;
  o.on = true;
  o.reltol = reltol;
  o.method = m;
  return o;
}

}  // namespace

// 1 kohm, 1 nF, a step of 1 V: tau 1 us, 5 us.
TEST(step_control_charges_an_rc) {
  auto solve = [](double, double he, std::span<const double> from, std::span<double> q) {
    q[0] = (from[0] / he + 1e-3) / (1.0 / he + 1e-3 / 1e-9);
  };
  auto error = [](std::span<const double> q, double t) {
    return std::fabs(q[0] / 1e-9 - (1 - std::exp(-t / 1e-6)));
  };
  const Run coarse = transient(options(1e-3), 1, 5e-6, solve, error),
            fine = transient(options(1e-5), 1, 5e-6, solve, error);
  CHECK(coarse.points < 64 && coarse.worst < 3e-4);
  CHECK(fine.points < 105 && fine.worst < 5.6e-5);
  const Run gear = transient(options(1e-3, StepOptions::Gear), 1, 5e-6, solve, error),
            euler = transient(options(1e-3, StepOptions::Euler), 1, 5e-6, solve, error);
  CHECK(gear.worst < 2e-3 && euler.worst < 2e-2);
}

// Series RLC, Q = 100, 20 periods of 1 MHz.
TEST(step_control_follows_an_rlc) {
  const double w = 2 * M_PI * 1e6;
  auto solve = [w](double, double he, std::span<const double> from, std::span<double> q) {
    // 0.01 i + v + dq0/dt = 1, i = dq1/dt; q0 = i / w, q1 = v / w
    // a i + v = r0; i - g v = r1
    const double g = 1 / (w * he), a = 0.01 + g, r0 = 1 + from[0] / he, r1 = -from[1] / he;
    const double v = (r0 - a * r1) / (1 + a * g), i = r1 + g * v;
    q[0] = i / w, q[1] = v / w;
  };
  auto error = [w](std::span<const double> q, double t) {
    const double z = 1 / 200., wd = w * std::sqrt(1 - z * z);
    return std::fabs(q[1] * w -
                     (1 - std::exp(-z * w * t) * (std::cos(wd * t) + z / std::sqrt(1 - z * z) * std::sin(wd * t))));
  };
  const Run coarse = transient(options(1e-3), 2, 20e-6, solve, error),
            fine = transient(options(1e-4), 2, 20e-6, solve, error);
  CHECK(coarse.points < 873 && coarse.worst < 0.2);
  CHECK(fine.points < 1937 && fine.worst < 0.04);
  CHECK(coarse.refused < coarse.points / 20);
}

// A capacitor across an ideal source that jumps at 1 us: the charge goes with it, and no step sees an impulse.
TEST(step_control_takes_a_jump_at_a_restart) {
  auto solve = [](double t, double, std::span<const double>, std::span<double> q) {
    q[0] = t > 1e-6 ? 1e-12 : 0.0;
  };
  auto error = [](std::span<const double>, double) {
    return 0.0;
  };
  const Run r = transient(options(1e-3), 1, 2e-6, solve, error, {1e-6});
  CHECK(r.refused == 0);
}

// The operands of `//! tolerance`.
TEST(step_control_reads_its_directive) {
  StepOptions o;
  std::string why;
  CHECK(parseTolerance("", o, why) && o.on && o.reltol == 1e-3 && o.method == StepOptions::Trap);
  CHECK(parseTolerance("text=grid method=gear maxstep=1n reltol=1e-5", o, why) && o.gridText &&
        o.method == StepOptions::Gear && o.maxStep == 1e-9 && o.reltol == 1e-5);
  for (const char* bad : {"reltol", "reltol=0", "reltol=-1", "reltol=x", "method=rk4", "steps=3"})
    CHECK(!parseTolerance(bad, o, why) && !why.empty());
}
