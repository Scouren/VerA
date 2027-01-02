// The analog operators and event functions of runtime/vams_sim.h (LRM 4.5, 5.10): what
// each one returns at an evaluation, its derivative, and the state it leaves.
//
// The integration method is the reference runner's: backward Euler from the last
// accepted point, on a grid the caller chooses. An operator never looks at anything but
// its arguments, the step and its own state, so the interpreter and compiled code that
// call these functions with the same numbers get the same answer.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <cstdio>

#include "vams/sim/op_state.h"
#include "vams_sim.h"
#include "vams_gm.h"

using vams::sim::HistMarks, vams::sim::newContent, vams::sim::histMark, vams::sim::histMarks, vams::sim::histReserve,
    vams::sim::histWrite;

namespace {

bool given(const double* args, uint32_t nargs, uint32_t k) {
  return k < nargs && !std::isnan(args[k]);
}
double arg(const double* args, uint32_t nargs, uint32_t k, double fallback) {
  return given(args, nargs, k) ? args[k] : fallback;
}

void clearPartials(double* partials, uint32_t nargs) {
  if (partials)
    for (uint32_t k = 0; k < nargs; ++k) partials[k] = 0.0;
}
void setPartial(double* partials, uint32_t nargs, uint32_t k, double value) {
  if (partials && k < nargs) partials[k] = value;
}

// A transient step from an accepted point at which this site was evaluated.
bool stepping(const vams_step* step, const vams_op_state* acc) {
  return step->dt > 0.0 && acc->valid;
}
// The step an integral is over (vams_step.int_dt).
double integrationStep(const vams_step* step) {
  return step->int_dt > 0.0 ? step->int_dt : step->dt;
}
// The step an event function looks back over.
double eventStep(const vams_step* step) {
  return step->event_dt > 0.0 ? step->event_dt : step->dt;
}

void histPush(vams_op_state* s, double v) {
  histReserve(s, s->hist_len + 1);
  s->hist[s->hist_len++] = v;
}

// The scalars of `from` without its history.
void copyScalars(vams_op_state* to, const vams_op_state* from) {
  to->valid = from->valid;
  to->flags = from->flags;
  to->a = from->a;
  to->b = from->b;
  to->retry_at = from->retry_at;
  to->breakpoint = from->breakpoint;
}

[[gnu::noinline]] void copyHistory(vams_op_state* to, const vams_op_state* from) {
  if (!from->hist_len) {
    to->hist_len = 0;
    histMark(to, {});
    return;
  }
  const HistMarks m = histMarks(from), was = histMarks(to);
  uint32_t there = 0;  // how much of it `to` has
  if (m.content && (was.content == m.content || was.begins == m.content))
    there = from->hist_len;
  else if (was.content && m.begins == was.content)
    there = to->hist_len;
  histReserve(to, from->hist_len);
  std::memcpy(to->hist + there, from->hist + there, (from->hist_len - there) * sizeof(double));
  to->hist_len = from->hist_len;
  histMark(to, m);
}

// A request of this evaluation to the simulator.
void requestBreakpoint(vams_op_state* next, double t) {
  if (!(next->flags & VAMS_OP_BREAKPOINT) || t < next->breakpoint) next->breakpoint = t;
  next->flags |= VAMS_OP_BREAKPOINT;
}
void requestRetry(vams_op_state* next, double t) {
  if (!(next->flags & VAMS_OP_RETRY) || t < next->retry_at) next->retry_at = t;
  next->flags |= VAMS_OP_RETRY;
}

// What an event function answers: it is there now, or has been at this time (VAMS_OP_HAPPENED).
double eventIs(bool now, const vams_op_state* acc, vams_op_state* next, uint8_t kind = VAMS_OP_CROSSING) {
  next->flags |= kind;
  if (!now && !(acc->flags & VAMS_OP_HAPPENED)) return 0.0;
  next->flags |= VAMS_OP_EVENT;
  return 1.0;
}

bool analysisIs(const vams_step* step, std::string_view name) {
  // LRM 4.6.1, table 4-22. A dc analysis is "dc" and "static"; the operating point a
  // transient starts from is "tran", "ic" and "static"; a transient point is "tran".
  switch (static_cast<vams_analysis>(step->analysis)) {
    case VAMS_ANALYSIS_STATIC: return name == "static";
    case VAMS_ANALYSIS_IC: return name == "ic" || name == "static" || name == "tran";
    case VAMS_ANALYSIS_NODESET: return name == "nodeset" || name == "static";
    case VAMS_ANALYSIS_DC: return name == "dc" || name == "static";
    case VAMS_ANALYSIS_TRAN: return name == "tran";
    case VAMS_ANALYSIS_AC: return name == "ac";
    case VAMS_ANALYSIS_NOISE: return name == "noise";
    case VAMS_ANALYSIS_AC_OP: return name == "ac" || name == "static";
    case VAMS_ANALYSIS_NOISE_OP: return name == "noise" || name == "static";
  }
  return false;
}

bool anyAnalysis(const vams_step* step, const vams_str* names, uint32_t nnames) {
  for (uint32_t k = 0; k < nnames; ++k)
    if (analysisIs(step, std::string_view(names[k].ptr ? names[k].ptr : "", names[k].ptr ? names[k].len : 0)))
      return true;
  return false;
}

// The output of a transition filter at time t: `b` before the first ramp, then each ramp
// (start, end, target) in turn.
double transitionAt(const vams_op_state* s, double t) {
  double y = s->b;
  for (uint32_t k = 0; k + 3 <= s->hist_len; k += 3) {
    double t0 = s->hist[k], t1 = s->hist[k + 1], target = s->hist[k + 2];
    if (t < t0) break;
    y = t >= t1 || t1 <= t0 ? target : y + (target - y) * (t - t0) / (t1 - t0);
    if (t < t1) break;
  }
  return y;
}

}  // namespace

extern "C" {

void vams_op_state_copy(vams_op_state* to, const vams_op_state* from) {
  if (to == from) return;
  copyScalars(to, from);
  // Every evaluation copies every operator's state, and most operators keep no history: short enough to be inlined
  // into the kernels.
  if (from->hist_len == 0 && !to->hist)
    to->hist_len = 0;
  else
    copyHistory(to, from);
}

void vams_op_state_free(vams_op_state* state) {
  std::free(state->hist);
  *state = vams_op_state{};
}

// ---- events (LRM 5.10) --------------------------------------------------------------------------

int vams_op_initial_step(const vams_step* step, const vams_str* names, uint32_t nnames) {
  return step->initial_step && (nnames == 0 || anyAnalysis(step, names, nnames)) ? 1 : 0;
}

int vams_op_final_step(const vams_step* step, const vams_str* names, uint32_t nnames) {
  return step->final_step && (nnames == 0 || anyAnalysis(step, names, nnames)) ? 1 : 0;
}

int vams_sys_analysis(const vams_step* step, const vams_str* names, uint32_t nnames) {
  return anyAnalysis(step, names, nnames) ? 1 : 0;
}

// With its own tolerances (time_tol, expr_tol: arguments `at` and `at` + 1), an event found
// outside the box they draw is late: the simulator is asked for a point just after the
// interpolated crossing first, where the event then fires (VerA 0.23's rule; LRM 5.10.3.1,
// 5.10.3.2).
static void locateCrossing(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                           uint32_t nargs, uint32_t at) {
  double x = arg(args, nargs, 0, 0.0), ttol = arg(args, nargs, at, 0.0), etol = arg(args, nargs, at + 1, 0.0);
  if (!given(args, nargs, at) && !given(args, nargs, at + 1)) ttol = step->event_tol;
  if (step->analysis != VAMS_ANALYSIS_TRAN || !stepping(step, acc) || !(ttol > 0.0 || etol > 0.0) || x == acc->a)
    return;
  double dt = eventStep(step), t = step->abstime;
  double tc = (t - dt) + acc->a / (acc->a - x) * dt;
  // (No tolerance is finer than this: some fifty doubles of a time. In a shorter step the value may not move by one rounding.)
  const double finest = 1e-14 * t;
  const bool late = (ttol > 0.0 && t - tc > ttol) || (etol > 0.0 && std::fabs(x) > etol);
  if (!late || t - tc <= finest) return;
  double d = ttol > 0.0 ? ttol : t - tc;
  if (etol > 0.0) d = std::min(d, etol * dt / std::fabs(x - acc->a));
  requestRetry(next, tc + std::max(d, finest) / 2.0);
}

// The side of the level that x is on for the next step. Where the event has been at this time already and the digital half has answered
// it, the point is solved again from a millionth of the step before (MixedRunner::leftLimit), and x, which goes another way from there,
// can end a hair beside the level. It is on the level, and crosses nothing from there, also at the next points while it is no farther away:
// it may hardly move on. (`breakpoint` of this site's state: how far that is.)
static void leaveSide(const vams_op_state* acc, vams_op_state* next, double x) {
  const bool happened = (acc->flags & VAMS_OP_HAPPENED) != 0;
  const double hair = happened ? 1e-5 * std::fabs(acc->a) : acc->a == 0.0 ? acc->breakpoint : 0.0;
  const bool there = std::fabs(x) <= hair;
  next->a = there ? 0.0 : x;
  next->breakpoint = !there ? 0.0 : happened ? 2.0 * std::fabs(x) : hair;
}

// Where x comes from: the last point or, where a digital value has made it jump at this time, the first solution of it.
struct From {
  bool below, above;
  explicit From(const vams_op_state* acc) : below(acc->a < 0.0), above(acc->a > 0.0) {
    if (!(acc->flags & VAMS_OP_LEFT) || std::fabs(acc->b) <= 1e-5 * std::fabs(acc->a)) return;
    below = below || acc->b < 0.0, above = above || acc->b > 0.0;
  }
};

// cross(x, dir, time_tol, expr_tol, enable): x goes through zero between two transient
// points, in the direction `dir` names (LRM 5.10.3.1).
double vams_op_cross(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                     uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  next->flags = 0;
  double x = arg(args, nargs, 0, 0.0), dir = arg(args, nargs, 1, 0.0), enable = arg(args, nargs, 4, 1.0);
  bool moving = stepping(step, acc);
  const From from(acc);
  bool rising = moving && from.below && x >= 0.0, falling = moving && from.above && x <= 0.0;
  next->valid = 1;
  leaveSide(acc, next, x);
  // LRM 5.10.3.1: a direction other than -1, 0 and +1 generates no event.
  bool fire = enable != 0.0 && ((rising && (dir == 0.0 || dir == 1.0)) || (falling && (dir == 0.0 || dir == -1.0)));
  if (fire && !(acc->flags & VAMS_OP_HAPPENED)) locateCrossing(step, acc, next, args, nargs, 2);
  return eventIs(fire, acc, next);
}

// above(x, time_tol, expr_tol, enable): x becomes non-negative; also at the first point
// of any analysis if it already is (LRM 5.10.3.2).
double vams_op_above(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                     uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  next->flags = 0;
  double x = arg(args, nargs, 0, 0.0), enable = arg(args, nargs, 3, 1.0);
  bool fire = x >= 0.0 && (!acc->valid || From(acc).below);
  next->valid = 1;
  leaveSide(acc, next, x);
  if (fire && enable != 0.0 && acc->valid && !(acc->flags & VAMS_OP_HAPPENED))
    locateCrossing(step, acc, next, args, nargs, 1);
  return eventIs(enable != 0.0 && fire, acc, next);
}

// timer(start, period, time_tol, enable): at `start`, and every `period` after it
// (LRM 5.10.3.3). An event time between the last accepted point (excluded) and this one
// (included) fires here.
double vams_op_timer(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                     uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  double start = arg(args, nargs, 0, 0.0), period = arg(args, nargs, 1, 0.0), enable = arg(args, nargs, 3, 1.0);
  // of a time reached by adding steps
  auto rounding = [&](double t) {
    return 1e-12 * std::max(std::fabs(start), std::fabs(t));
  };
  auto eventsUpTo = [&](double t) -> double {
    if (t < start - rounding(t)) return 0.0;
    return period > 0.0 ? std::floor((t - start) / period + 1e-9) + 1.0 : 1.0;
  };
  double now = eventsUpTo(step->abstime);
  bool fire;
  if (step->has_accepted && step->dt > 0.0) {
    fire = now > eventsUpTo(step->t_accepted);
  } else {  // no step to look back over: an event time must be this very point
    double last = period > 0.0 && now > 0.0 ? start + (now - 1.0) * period : start;
    fire = now > 0.0 && std::fabs(step->abstime - last) <= rounding(step->abstime);
  }
  next->valid = 1;
  next->flags = 0;
  // The next event time after this point is a breakpoint, also while disabled: a step
  // never jumps over a grid time, so an enable turned on later (by the digital half, at
  // a solution again at the same time) does not fire the event it passed (LRM 5.10.3.3).
  {
    if (step->abstime < start - rounding(step->abstime))
      requestBreakpoint(next, start);
    else if (period > 0.0)
      requestBreakpoint(next, start + now * period);
  }
  return eventIs(enable != 0.0 && fire, acc, next, 0);
}

// absdelta(x, delta, time_tol, expr_tol, enable) (LRM 5.10.3.4): an event at the first
// point and at every dc sweep point, when enable turns non-zero, when x has moved by delta
// from its value at the last event (not within time_tol of that event), and when x turns
// back by expr_tol from its extreme. delta = 0: every point at which x changed. An event
// that lies inside the step (x passed the threshold before this point) is located by a
// retry at the interpolated time. expr_tol absent or 0: 1e-12.
// State: a = x at the last event, b = time of the last event; hist = (direction, extreme
// since the direction was set, enable at the last point, x at the last point).
double vams_op_absdelta(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                        uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  next->flags = 0;
  double x = arg(args, nargs, 0, 0.0), delta = arg(args, nargs, 1, 0.0), ttol = arg(args, nargs, 2, 0.0),
         etol = arg(args, nargs, 3, 0.0);
  if (!(etol > 0.0)) etol = 1e-12;
  if (!(ttol > 0.0)) ttol = 0.0;
  bool enabled = arg(args, nargs, 4, 1.0) != 0.0;
  const double t = step->abstime, dt = eventStep(step);
  histWrite(next, 4);
  bool first = !acc->valid || acc->hist_len < 4;
  double dir = first ? 0.0 : acc->hist[0], ext = first ? x : acc->hist[1];
  bool wasEnabled = !first && acc->hist[2] != 0.0;
  double xPrev = first ? x : acc->hist[3];
  bool fire = false;
  auto event = [&] {
    fire = true;
    next->a = x;
    next->b = t;
    dir = 0.0;
    ext = x;
  };
  if (acc->flags & VAMS_OP_HAPPENED) {
    event();
  } else if (enabled && (first || !wasEnabled || (step->dt == 0.0 && step->analysis == VAMS_ANALYSIS_DC))) {
    event();
  } else if (enabled) {
    double ref = acc->a, change = x - ref;
    bool timeOk = t - acc->b >= ttol * (1.0 - 1e-9);
    // The controls (delta, the tolerances, a changed enable aside) never trigger an event:
    // only a change of x does (5.10.3.4).
    if (x == xPrev) {
    } else if (delta == 0.0) {
      event();
    } else if (std::fabs(change) > delta && timeOk) {
      // Where x first passed ref +- delta inside the step (by half of expr_tol, so that the
      // retried point is past the threshold), at the earliest time_tol after the last event.
      double tc = t;
      if (dt > 0.0 && std::fabs(change) > delta + etol) {
        double target = ref + (change > 0 ? delta + 0.5 * etol : -delta - 0.5 * etol);
        double f = (target - xPrev) / (x - xPrev);
        if (f > 0.0 && f < 1.0) tc = (t - dt) + f * dt;
      }
      if (ttol > 0.0) tc = std::max(tc, acc->b + ttol);
      if (dt > 0.0 && tc < t - 1e-9 * dt)
        requestRetry(next, tc);
      else
        event();
    } else {
      // A turn of direction by more than expr_tol.
      if (dir == 0.0) {
        if (std::fabs(x - ref) >= etol * (1.0 - 1e-9)) dir = x > ref ? 1.0 : -1.0, ext = x;
      } else if ((dir > 0.0 && x >= ext) || (dir < 0.0 && x <= ext)) {
        ext = x;
      } else if ((dir > 0.0) == (x < xPrev) && std::fabs(ext - x) >= etol * (1.0 - 1e-9)) {
        double d = -dir;
        event();
        dir = d;
      }
    }
  }
  if (fire && dir == 0.0 && !first && wasEnabled && std::fabs(x - xPrev) > 0.0) dir = x > xPrev ? 1.0 : -1.0;
  next->valid = 1;
  next->hist[0] = dir;
  next->hist[1] = ext;
  next->hist[2] = enabled ? 1.0 : 0.0;
  next->hist[3] = x;
  return eventIs(fire, acc, next);
}

// ---- analog operators (LRM 4.5) -------------------------------------------------------------------

// idt(x, ic, assert, abstol): y(t) = y(t - dt) + dt x(t). A static solve, the first
// point and an asserted reset yield the initial condition (LRM 4.5.4).
double vams_op_idt(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                   uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  double x = arg(args, nargs, 0, 0.0), ic = arg(args, nargs, 1, 0.0);
  bool reset = arg(args, nargs, 2, 0.0) != 0.0;
  double y;
  if (stepping(step, acc) && !reset) {
    const double h = integrationStep(step);
    y = acc->a + h * x;
    setPartial(partials, nargs, 0, h);
  } else {
    y = ic;
    if (given(args, nargs, 1)) setPartial(partials, nargs, 1, 1.0);
  }
  next->valid = 1;
  next->flags |= VAMS_OP_DYNAMIC | (reset ? VAMS_OP_RESET : 0);
  next->a = y;
  next->b = x;
  return y;
}

// idtmod(x, ic, modulus, offset, abstol): the integral kept in [offset, offset + modulus)
// (LRM 4.5.5). Without a modulus it is idt without the reset.
double vams_op_idtmod(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                      uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  double x = arg(args, nargs, 0, 0.0), ic = arg(args, nargs, 1, 0.0);
  double y;
  if (stepping(step, acc)) {
    const double h = integrationStep(step);
    y = acc->a + h * x;
    setPartial(partials, nargs, 0, h);
  } else {
    y = ic;
    if (given(args, nargs, 1)) setPartial(partials, nargs, 1, 1.0);
  }
  if (given(args, nargs, 2)) {
    double modulus = args[2], offset = arg(args, nargs, 3, 0.0);
    if (modulus > 0.0) {
      double w = vams_gm_fmod(y - offset, modulus);
      if (w < 0.0) w += modulus;
      if (w >= modulus) w = 0.0;  // -1e-20 + modulus rounds to the modulus: below the upper bound (4.5.5)
      y = offset + w;
      if (y >= offset + modulus) y = offset;
    }
  }
  next->valid = 1;
  next->flags |= VAMS_OP_DYNAMIC;
  next->a = y;
  next->b = x;
  return y;
}

// absdelay(x, td, maxdelay): x as it was `td` ago, by linear interpolation between the
// accepted points; before the history starts, its first value (LRM 4.5.7).
double vams_op_absdelay(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                        uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  double x = arg(args, nargs, 0, 0.0), td = std::max(0.0, arg(args, nargs, 1, 0.0));
  // Without maxdelay, td keeps the value of its first evaluation; with it, td may vary
  // but not beyond maxdelay (LRM 4.5.7). state b: the frozen td; a: maxdelay, a dynamic
  // expression in a constant slot, as it was at the start of the analysis (LRM 4.5.14).
  double maxdelay = given(args, nargs, 2) ? (acc->valid ? acc->a : std::max(0.0, args[2])) : 0.0;
  if (given(args, nargs, 2))
    td = std::min(td, maxdelay);
  else if (acc->valid)
    td = acc->b;
  bool moving = stepping(step, acc);
  uint64_t accepted = histMarks(acc).content;  // what `next` begins with
  vams_op_state_copy(next, acc);
  next->valid = 1;
  next->flags = VAMS_OP_DYNAMIC;
  next->a = maxdelay;
  next->b = td;
  // A point takes the place of what was there at its time: a static solve is accepted iterate
  // by iterate by some hosts (OSDI), and only the last one is where the waveform starts.
  while (next->hist_len >= 2 && next->hist[next->hist_len - 2] >= step->abstime) next->hist_len -= 2;
  if (next->hist_len < acc->hist_len) accepted = 0;  // it no longer begins with the accepted history
  // What no later point can ask for is dropped: samples older than the longest delay still
  // possible, but for the last of them (the interpolation needs it).
  {
    const double oldest = step->abstime - (given(args, nargs, 2) ? maxdelay : td);
    uint32_t drop = 0;
    while (drop + 4 <= next->hist_len && next->hist[drop + 2] <= oldest) drop += 2;
    if (drop >= 64) {  // in blocks: the copy of what stays is shared by many points
      std::memmove(next->hist, next->hist + drop, (next->hist_len - drop) * sizeof(double));
      next->hist_len -= drop;
      accepted = 0;
    }
  }
  // under step control: the waveform has a corner or a jump at the accepted point
  if (step->afresh && moving && next->hist_len >= 2) {
    histPush(next, next->hist[next->hist_len - 2]);
    histPush(next, acc->retry_at);
  }
  histPush(next, step->abstime);
  histPush(next, x);
  histMark(next, {newContent(), accepted});
  if (!moving || td <= 0.0) {
    setPartial(partials, nargs, 0, 1.0);
    return x;
  }
  double tq = step->abstime - td;
  const double* hs = next->hist;  // (time, value) pairs, ascending
  size_t n = next->hist_len / 2;
  size_t k = 0;  // the first sample not before tq, or the current point
  for (size_t many = n - 1; many > 0;)
    if (const size_t half = many / 2; hs[2 * (k + half)] < tq)
      k += half + 1, many -= half + 1;
    else
      many = half;
  if (step->int_dt > 0.0)  // the corners of the input still ahead (two samples of one time) are breakpoints
    for (size_t j = std::max<size_t>(k, 1); j < n; ++j)
      if (hs[2 * j] == hs[2 * (j - 1)] && hs[2 * j] + td > step->abstime * (1 + 1e-12)) {
        requestBreakpoint(next, hs[2 * j] + td);
        break;
      }
  if (tq <= hs[0]) return hs[1];
  const double t0 = hs[2 * (k - 1)], t1 = hs[2 * k];
  const double f = t1 > t0 ? (tq - t0) / (t1 - t0) : 1.0;
  if (k + 1 == n) setPartial(partials, nargs, 0, f);  // interpolating towards the current point
  // a delay that varies
  if (given(args, nargs, 2) && args[1] > 0.0 && args[1] < maxdelay && t1 > t0)
    setPartial(partials, nargs, 1, -(hs[2 * k + 1] - hs[2 * (k - 1) + 1]) / (t1 - t0));
  return hs[2 * (k - 1) + 1] + f * (hs[2 * k + 1] - hs[2 * (k - 1) + 1]);
}

// transition(x, td, rise, fall, ttol): a piecewise-constant input becomes a
// piecewise-linear output. A change of the input seen at this point starts a ramp `td`
// later that takes the rise or the fall time (LRM 4.5.8).
double vams_op_transition(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                          uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  double x = arg(args, nargs, 0, 0.0), td = std::max(0.0, arg(args, nargs, 1, 0.0)),
         rise = std::max(0.0, arg(args, nargs, 2, 0.0));
  double fall = given(args, nargs, 3) ? std::max(0.0, args[3]) : rise;
  if (!stepping(step, acc)) {  // a static solve, or the first point: the output is the input
    next->valid = 1;
    next->flags = VAMS_OP_DYNAMIC;
    next->a = x;
    next->b = x;
    next->hist_len = 0;
    setPartial(partials, nargs, 0, 1.0);
    return x;
  }
  vams_op_state_copy(next, acc);
  histMark(next, {});
  next->valid = 1;
  if (x != acc->a) {
    // A change of the input seen now starts a ramp `td` later. Ramps that would start
    // after it are cancelled. If a ramp is still running then, it is interrupted: the
    // readjusted ramp leaves from where the output is (ti, vi) with the slope LRM 4.5.8
    // gives (figures 4-7 .. 4-12): towards the original direction, the original origin
    // v1 sets the slope, (v3 - v1) / t; against it, the original destination v2 does,
    // (v3 - v2) / t; t is the rise or the fall time of the new move.
    double t0 = step->abstime + td;
    next->hist_len = 0;
    for (uint32_t k = 0; k + 3 <= acc->hist_len; k += 3)
      if (acc->hist[k] < t0)
        for (uint32_t j = 0; j < 3; ++j) histPush(next, acc->hist[k + j]);
    double vi = transitionAt(next, t0);
    double duration = x > vi ? rise : fall;
    for (uint32_t k = 0; k + 3 <= next->hist_len; k += 3) {
      double start = next->hist[k], end = next->hist[k + 1];
      if (!(start < t0 && end > t0)) continue;
      double v1 = transitionAt(next, start), v2 = next->hist[k + 2];
      bool rising = v2 > v1;
      bool onward = rising ? x > vi : x < vi;
      double origin = onward ? v1 : v2;
      double slope = duration > 0.0 ? (x - origin) / duration : 0.0;
      duration = slope != 0.0 && std::isfinite(slope) ? std::max(0.0, (x - vi) / slope) : 0.0;
      next->hist[k + 1] = t0;  // the interrupted ramp ends at the interruption, at vi
      next->hist[k + 2] = vi;
    }
    histPush(next, t0);
    histPush(next, t0 + duration);
    histPush(next, x);
    next->a = x;
  }
  // A ramp that is over is only the value the output goes on from: the list keeps those under way and to come.
  uint32_t over = 0;
  for (; over < next->hist_len && next->hist[over + 1] <= step->abstime; over += 3) next->b = next->hist[over + 2];
  if (over) std::memmove(next->hist, next->hist + over, (next->hist_len -= over) * sizeof(double));
  // The corners of the ramps still ahead are breakpoints.
  next->flags = VAMS_OP_DYNAMIC;
  for (uint32_t k = 0; k + 3 <= next->hist_len; k += 3)
    for (int j = 0; j < 2; ++j)
      if (next->hist[k + j] > step->abstime) requestBreakpoint(next, next->hist[k + j]);
  return transitionAt(next, step->abstime);
}

// slew(x, max_pos_rate, max_neg_rate): the output follows the input no faster than the
// given rates (LRM 4.5.9). One rate: the other is its negative. A rate of 0 or none: no limit.
double vams_op_slew(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                    uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  double x = arg(args, nargs, 0, 0.0);
  double up = given(args, nargs, 1) ? args[1] : INFINITY;
  double down = given(args, nargs, 2) ? args[2] : -up;
  double y = x;
  bool limited = false;
  if (stepping(step, acc)) {
    double hi = acc->a + step->dt * std::fabs(up), lo = acc->a - step->dt * std::fabs(down);
    if (std::isfinite(up) && up != 0.0 && y > hi) y = hi, limited = true;
    if (std::isfinite(down) && down != 0.0 && y < lo) y = lo, limited = true;
  }
  if (!limited) setPartial(partials, nargs, 0, 1.0);
  next->valid = 1;
  next->flags |= VAMS_OP_DYNAMIC;
  next->a = y;
  return y;
}

// last_crossing(x, dir): the time of the last zero crossing, interpolated within the
// step; negative before the first one (LRM 4.5.10).
double vams_op_last_crossing(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args,
                             uint32_t nargs, double* partials) {
  clearPartials(partials, nargs);
  double x = arg(args, nargs, 0, 0.0), dir = arg(args, nargs, 1, 0.0);
  bool moving = stepping(step, acc);
  double when = acc->valid ? acc->b : -1.0;
  // At a discontinuity the state is that of the solution just before it (VAMS_OP_DYNAMIC): a value that jumps over 0 does
  // it then, and not somewhere in the step that came before.
  const double from = step->event_dt > 0.0 ? step->abstime - step->dt : step->t_accepted;
  bool rising = moving && acc->a < 0.0 && x >= 0.0, falling = moving && acc->a > 0.0 && x <= 0.0;
  if ((rising && (dir == 0.0 || dir == 1.0)) || (falling && (dir == 0.0 || dir == -1.0)))
    when = from + (step->abstime - from) * (x != acc->a ? (0.0 - acc->a) / (x - acc->a) : 1.0);
  next->valid = 1;
  next->flags = VAMS_OP_DYNAMIC;
  next->a = x;
  next->b = when;
  return when;
}

// $limit(access, ...): limiting is a matter between the model and the solver's
// iteration; this solver does none, so the value is the access itself (LRM 9.17.3).
double vams_op_limit(const vams_step*, const vams_op_state*, vams_op_state* next, const double* args, uint32_t nargs,
                     double* partials) {
  clearPartials(partials, nargs);
  setPartial(partials, nargs, 0, 1.0);
  next->valid = 1;
  return arg(args, nargs, 0, 0.0);
}

// ---- small-signal sources ---------------------------------------------------------------------------

double vams_op_ac_stim(const vams_step* step, vams_str analysis, const double* args, uint32_t nargs) {
  std::string_view name =
      analysis.ptr && analysis.len ? std::string_view(analysis.ptr, analysis.len) : std::string_view("ac");
  bool small = step->analysis == VAMS_ANALYSIS_AC || step->analysis == VAMS_ANALYSIS_NOISE;
  if (!small || !analysisIs(step, name)) return 0.0;
  double mag = arg(args, nargs, 0, 1.0), phase = arg(args, nargs, 1, 0.0);
  return mag * vams_gm_cos(phase);
}
int vams_op_ac_phasor(const vams_step* step, vams_str analysis, const double* args, uint32_t nargs, double* re,
                      double* im) {
  std::string_view name =
      analysis.ptr && analysis.len ? std::string_view(analysis.ptr, analysis.len) : std::string_view("ac");
  *re = *im = 0.0;
  if (step->analysis != VAMS_ANALYSIS_AC || !analysisIs(step, name)) return 0;
  double mag = arg(args, nargs, 0, 1.0), phase = arg(args, nargs, 1, 0.0);
  *re = mag * vams_gm_cos(phase);
  *im = mag * vams_gm_sin(phase);
  return 1;
}
double vams_op_white_noise(const vams_step*, const double*, uint32_t) {
  return 0.0;
}
double vams_op_flicker_noise(const vams_step*, const double*, uint32_t) {
  return 0.0;
}

double vams_sys_vt(double temperature) {
  return 1.380649e-23 * temperature / 1.602176634e-19;
}

}  // extern "C"
