// The analog operators of the run-time library (src/sim/analog_ops.cpp), called as a kernel calls them.
#include <cmath>
#include <cstdint>
#include <format>
#include <random>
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
    const double v =
        vams_op_absdelay(&step, &acc, &next, args.data(), static_cast<uint32_t>(args.size()), partials.data());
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
  CHECK_EQ(s.at(1.0, 1.0, {7.0, 2.0}), 5.0);  // 2 s back: before the start, its value
  CHECK_EQ(s.at(2.0, 1.0, {9.0, 2.0}), 5.0);
  CHECK_EQ(s.at(3.0, 1.0, {9.0, 2.0}), 7.0);
  // the same time again, as a static point: it takes the place, the past stays
  CHECK_EQ(s.at(3.0, 0.0, {4.0, 2.0}), 4.0);
  CHECK_EQ(s.at(4.0, 1.0, {0.0, 2.0}), 9.0);
}

// What no delay reaches any more is dropped, and the values are those of the whole history.
TEST(a_delay_keeps_only_the_history_it_can_reach) {
  for (bool bounded : {false, true}) {  // the delay fixed at its first value; varying below maxdelay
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
      if (k > 0) {  // over everything there was, as the operator interpolates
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
    CHECK(longest < 200);  // at most 0.9 s of steps of 10 to 70 ms, two numbers each
  }
}

// A ramp that is over leaves the history, or a clock's 10^5 edges would be copied at every evaluation.
TEST(a_transition_keeps_only_the_ramps_ahead) {
  vams_op_state acc{}, next{};
  uint32_t longest = 0;
  for (int k = 0; k <= 4000; ++k) {  // a clock of period 2 on a grid of 0.25, delayed by 2.5, edges of 0.5
    vams_step step{};
    step.abstime = 0.25 * k, step.dt = k ? 0.25 : 0.0, step.analysis = k ? VAMS_ANALYSIS_TRAN : VAMS_ANALYSIS_DC;
    const double args[] = {k % 8 >= 4 ? 1.0 : 0.0, 2.5, 0.5, 0.5};
    const double got = vams_op_transition(&step, &acc, &next, args, 4, nullptr);
    const int phase = k < 10 ? 0 : (k - 10) % 8;  // of the delayed clock
    CHECK_EQ(got, k < 14       ? 0.0
                  : phase == 0 ? 1.0
                  : phase == 1 ? 0.5
                  : phase < 4  ? 0.0
                  : phase == 4 ? 0.0
                  : phase == 5 ? 0.5
                               : 1.0);
    vams_op_state_copy(&acc, &next);
    longest = std::max(longest, acc.hist_len);
  }
  CHECK(longest <= 12);
  vams_op_state_free(&acc), vams_op_state_free(&next);
}

// A site shares the accepted history between its states (vams/sim/op_state.h). It answers as one
// whose next state is a new one each time, so that all is copied: also after rejected
// evaluations, steps back in time, and a state that was put aside and brought back.
TEST(a_shared_delay_history_is_the_copied_one) {
  std::mt19937_64 gen(4);
  for (int run = 0; run < 40; ++run) {
    vams_op_state acc{}, next{}, aside{}, plainAcc{};
    double t = 0.0;
    const double delay = 1.0 + double(gen() % 30);
    for (int point = 0; point < 200; ++point) {
      vams_op_state plain{};
      double at = t;
      for (uint64_t k = 0, evaluations = 1 + gen() % 4; k < evaluations; ++k) {
        at = t + (point < 2 ? 0.0 : double(1 + gen() % 8) / 4.0);
        const double x = double(gen() % 1000) / 7.0;
        const double args[] = {x, delay};
        double p[2], q[2];
        vams_step step{};
        step.abstime = at, step.dt = at - t, step.analysis = at > t ? VAMS_ANALYSIS_TRAN : VAMS_ANALYSIS_DC;
        const uint64_t what = gen() % 6;
        if (what == 0) vams_op_state_copy(&aside, &next);
        if (what == 1) vams_op_state_copy(&next, &aside);
        vams_op_state_free(&plain);
        CHECK_EQ(vams_op_absdelay(&step, &acc, &next, args, 2, p),
                 vams_op_absdelay(&step, &plainAcc, &plain, args, 2, q));
        CHECK_EQ(p[0], q[0]);
      }
      if (gen() % 5 == 0) {  // rejected
        vams_op_state_free(&plain);
        continue;
      }
      vams_op_state_copy(&acc, &next);
      vams_op_state_free(&plainAcc);
      plainAcc = plain;
      t = at;
      CHECK_EQ(acc.hist_len, plainAcc.hist_len);
      bool same = true;
      for (uint32_t k = 0; k < acc.hist_len && k < plainAcc.hist_len; ++k)
        same = same && acc.hist[k] == plainAcc.hist[k];
      CHECK(same);
    }
    for (vams_op_state* s : {&acc, &next, &aside, &plainAcc}) vams_op_state_free(s);
  }
}
