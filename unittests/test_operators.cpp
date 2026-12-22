// The analog operators of the run-time library (src/sim/analog_ops.cpp), called as a kernel calls them.
#include <cmath>
#include <cstdint>
#include <format>
#include <vector>

#include "../runtime/vams_sim.h"
#include "helpers.h"

namespace {
// One call site through a run: every point is evaluated and accepted.
struct Site {
  vams_op_state acc{}, next{};
  ~Site() { vams_op_state_free(&acc), vams_op_state_free(&next); }
  double at(double t, double dt, std::vector<double> args) {
    vams_step step{};
    step.abstime = t, step.dt = dt, step.analysis = dt > 0.0 ? VAMS_ANALYSIS_TRAN : VAMS_ANALYSIS_DC;
    std::vector<double> partials(args.size());
    const double v = vams_op_absdelay(&step, &acc, &next, args.data(), static_cast<uint32_t>(args.size()), partials.data());
    vams_op_state_copy(&acc, &next);
    return v;
  }
};
}  // namespace

// A host may accept every iterate of a static solve (OSDI has no other way): the waveform starts at
// the last one, and the history does not grow with their number.
TEST(a_delay_starts_from_the_last_static_iterate) {
  Site s;
  for (double x : {1.0, 2.0, 5.0}) CHECK_EQ(s.at(0.0, 0.0, {x, 2.0}), x);
  CHECK_EQ(s.acc.hist_len, 2u);
  CHECK_EQ(s.at(1.0, 1.0, {7.0, 2.0}), 5.0);   // 2 s back: before the start, its value
  CHECK_EQ(s.at(2.0, 1.0, {9.0, 2.0}), 5.0);
  CHECK_EQ(s.at(3.0, 1.0, {9.0, 2.0}), 7.0);
  CHECK_EQ(s.at(3.0, 0.0, {4.0, 2.0}), 4.0);   // the same time again, as a static point: it takes the place, the past stays
  CHECK_EQ(s.at(4.0, 1.0, {0.0, 2.0}), 9.0);
}

// What no delay reaches any more is dropped, and the values are those of the whole history.
TEST(a_delay_keeps_only_the_history_it_can_reach) {
  for (bool bounded : {false, true}) {   // the delay fixed at its first value; varying below maxdelay
    Site s;
    std::vector<double> times, values;
    double t = 0.0;
    size_t wrong = 0;
    uint32_t longest = 0;
    for (int k = 0; k < 5000; ++k) {
      const double dt = k == 0 ? 0.0 : 0.01 * (1 + k % 7);
      t += dt;
      const double x = std::sin(3.0 * t) + 0.1 * t, td = bounded ? 0.5 + 0.4 * std::sin(t) : 0.7;
      const double got = s.at(t, dt, bounded ? std::vector<double>{x, td, 0.9} : std::vector<double>{x, td});
      times.push_back(t), values.push_back(x);
      double want = x;
      if (k > 0) {   // over everything there was, as the operator interpolates
        const double tq = t - td;
        want = values[0];
        for (size_t i = 1; tq > times[0] && i < times.size(); ++i) {
          if (tq > times[i] && i + 1 < times.size()) continue;
          want = values[i - 1] + (tq - times[i - 1]) / (times[i] - times[i - 1]) * (values[i] - values[i - 1]);
          break;
        }
      }
      wrong += got != want;
      longest = std::max(longest, s.acc.hist_len);
    }
    if (wrong) ut::fail(__FILE__, __LINE__, std::format("{} of 5000 delayed values differ", wrong));
    CHECK(longest < 200);   // at most 0.9 s of steps of 10 to 70 ms, two numbers each
  }
}
