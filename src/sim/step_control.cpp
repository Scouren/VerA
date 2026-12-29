// The step controller of the runners (vams/sim/step_control.h).
#include "vams/sim/step_control.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

#include "vams/sim/testbench.h"

namespace vams {
namespace {

// times the tolerance: a refused step costs a solution, one that is a little too long costs less
constexpr double kReject = 2.0;
constexpr double kSafety = 0.8, kGrow = 2.0;
constexpr double kShort = 1e-4;    // of the first step: the solutions of a restart
constexpr double kShorter = 1e-6;  // of those: tells a charge that jumps from one that moves fast

}  // namespace

bool parseTolerance(std::string_view text, StepOptions& to, std::string& why) {
  to.on = true;
  size_t at = 0;
  auto blank = [](char c) {
    return c == ' ' || c == '\t' || c == ',';
  };
  while (true) {
    while (at < text.size() && blank(text[at])) ++at;
    if (at == text.size()) return true;
    size_t end = at;
    while (end < text.size() && !blank(text[end])) ++end;
    const std::string_view word = text.substr(at, end - at);
    at = end;
    const size_t eq = word.find('=');
    const std::string_view name = word.substr(0, eq),
                           value = eq == std::string_view::npos ? std::string_view() : word.substr(eq + 1);
    double* number = name == "reltol"    ? &to.reltol
                     : name == "trtol"   ? &to.trtol
                     : name == "chgtol"  ? &to.chgtol
                     : name == "maxstep" ? &to.maxStep
                     : name == "minstep" ? &to.minStep
                                         : nullptr;
    if (number) {
      if (!parseTbNumber(value, *number) || !(*number > 0.0) || !std::isfinite(*number))
        return why = "`" + std::string(word) + "`: expected a number greater than 0", false;
    } else if (name == "method" && (value == "trap" || value == "gear" || value == "euler")) {
      to.method = value == "trap" ? StepOptions::Trap : value == "gear" ? StepOptions::Gear : StepOptions::Euler;
    } else if (name == "text" && (value == "all" || value == "grid")) {
      to.gridText = value == "grid";
    } else {
      return why = "`" + std::string(word) +
                   "`: expected reltol=, trtol=, chgtol=, maxstep=, minstep=, method=trap|gear|euler or text=all|grid",
             false;
    }
  }
}

void StepControl::begin(const StepOptions& options, std::span<const ChargeSite> sites, double first, double last) {
  o_ = options;
  on_ = o_.on && last > first;
  if (!on_) return;
  n_ = sites.size();
  kind_.resize(n_), slopeTol_.resize(n_), valueTol_.resize(n_);
  sampled_ = n_;
  for (size_t k = 0; k < n_; ++k) {
    kind_[k] = sites[k].kind;
    if (kind_[k] == ChargeSite::Sampled) sampled_ = std::min(sampled_, k);
    const bool charge = sites[k].kind == ChargeSite::Charge;
    const double abstol = sites[k].abstol > 0.0 ? sites[k].abstol : charge ? 1e-12 : 0.0;
    slopeTol_[k] = charge ? abstol : 0.0;
    valueTol_[k] = charge ? o_.reltol * (o_.chgtol / 1e-12) * abstol : abstol;
  }
  for (std::vector<double>& v : q_) v.assign(n_, 0.0);
  for (std::vector<double>& v : i_) v.assign(n_, 0.0);
  for (std::vector<double>* v : {&first_, &turn_, &ref_, &wrap_, &peak_}) v->assign(n_, 0.0);
  t_.fill(first);
  points_ = 0;
  h_ = he_ = hBefore_ = 0.0;
  maxStep_ = o_.maxStep > 0.0 ? o_.maxStep : (last - first) / 50.0;
  minStep_ = o_.minStep > 0.0 ? o_.minStep : 1e-15 * last;
  want_ = maxStep_;
  reserve_ = 0.0;
  method_ = StepOptions::Euler;
  ringing_ = damped_ = 0;
  fresh_ = true;
}

double StepControl::propose(double from, double stop, double bound) {
  const double gap = stop - from;
  double h = std::min({want_, maxStep_, std::max(bound, minStep_)});
  if (h >= gap * (1 - 1e-9)) return stop;
  if (h > 0.5 * gap) h = 0.5 * gap;  // two equal steps to a stop, never a sliver
  return from + h;
}

double StepControl::formEuler(double h) {
  method_ = StepOptions::Euler;
  std::ranges::copy(q_[at(1)], ref_.begin());
  return h_ = he_ = h;
}

double StepControl::form(double h) {
  h_ = h;
  const std::vector<double>&q1 = q_[at(1)], &q2 = q_[at(2)];
  if (points_ == 0 || o_.method == StepOptions::Euler) {
    method_ = StepOptions::Euler;
    he_ = h;
    std::ranges::copy(q1, ref_.begin());
  } else if (points_ == 1 || (o_.method == StepOptions::Trap && damped_ == 0)) {
    method_ = StepOptions::Trap;
    he_ = 0.5 * h;
    const std::vector<double>& i1 = before();
    for (size_t k = 0; k < n_; ++k) ref_[k] = q1[k] + he_ * i1[k];
  } else {
    method_ = StepOptions::Gear;
    const double r = h / hBefore_;
    he_ = h * (1 + r) / (1 + 2 * r);
    const double w = he_ * r * r / (h * (1 + r));
    for (size_t k = 0; k < n_; ++k) ref_[k] = q1[k] + w * (q1[k] - q2[k]);
  }
  return he_;
}

void StepControl::solved() {
  std::vector<double>&q = q_[at(0)], &i = i_[newSlope_];
  const std::vector<double>& last = q_[at(1)];
  for (size_t k = 0; k < n_; ++k) {
    wrap_[k] = 0.0;
    if (std::isnan(q[k])) {  // not evaluated
      q[k] = last[k];
      i[k] = 0.0;
    } else if (kind_[k] == ChargeSite::Charge) {
      i[k] = he_ > 0.0 ? (q[k] - ref_[k]) / he_ : 0.0;
    } else if (kind_[k] != ChargeSite::Integral) {  // (its slope is wanted at a restart only)
      i[k] = fresh_ && he_ > 0.0 ? (q[k] - ref_[k]) / he_ : 0.0;
    } else if (he_ > 0.0) {  // a modulus or a reset is no jump of what is integrated
      const double y = ref_[k] + he_ * i[k];
      wrap_[k] = q[k] - y;
      q[k] = y;
    }
  }
}

double StepControl::tolerance(size_t k, double q0, double q1, double i0, double i1) const {
  const double slope = h_ * (slopeTol_[k] + o_.reltol * std::max(std::fabs(i0), std::fabs(i1)));
  const double value = std::max(o_.reltol * std::max({std::fabs(q0), std::fabs(q1), peak_[k]}), valueTol_[k]);
  return o_.trtol * std::max(slope, value) + DBL_MIN;
}

// The divided difference of order + 1 of the solution and the points before it, as a weighted sum of their
// values and of the slope after the restart: all sites have the same times.
StepControl::Weights StepControl::difference(int order) const {
  const int nodes = order + 2;
  constexpr int kFirst = 4;  // the slope's place
  std::array<Weights, 4> w{};
  std::array<double, 4> time{};
  for (int j = 0; j < nodes; ++j) {
    const int age = std::min<int>(j, static_cast<int>(points_) + 1);  // the restart twice
    w[j][age] = 1.0;
    time[j] = j == 0 ? t_[at(1)] + h_ : t_[at(age)];
  }
  for (int level = 1; level < nodes; ++level)
    for (int j = 0; j + level < nodes; ++j) {
      const double span = time[j] - time[j + level];
      if (span == 0.0)
        w[j] = {}, w[j][kFirst] = 1.0;
      else
        for (int a = 0; a < 5; ++a) w[j][a] = (w[j][a] - w[j + 1][a]) / span;
    }
  return w[0];
}

bool StepControl::judge() {
  const double h = h_, hp = hBefore_;
  const double *q0 = q_[at(0)].data(), *q1 = q_[at(1)].data(), *q2 = q_[at(2)].data(), *q3 = q_[at(3)].data();
  const double *f = first_.data(), *i0 = i_[newSlope_].data(), *i1 = before().data();
  // The largest error of the sites [from, to), c times a divided difference, over its tolerance.
  auto worst = [&](size_t from, size_t to, int order, double c) {
    Weights w = difference(order);
    for (double& v : w) v *= c;
    double ratio = 0.0;
    bool finite = true;
    for (size_t k = from; k < to; ++k) {
      const double r = std::fabs(w[0] * q0[k] + w[1] * q1[k] + w[2] * q2[k] + w[3] * q3[k] + w[4] * f[k]) /
                       tolerance(k, q0[k], q1[k], i0[k], i1[k]);
      ratio = std::max(ratio, r);
      finite &= r - r == 0.0;
    }
    return finite ? ratio : INFINITY;
  };
  auto factorOf = [](double ratio, int order) {
    return kSafety * std::pow(std::max(ratio, 1e-12), -1.0 / (order + 1));
  };
  const int order = euler() ? 1 : 2;
  double ratio = worst(0, sampled_, order,
                       euler()                        ? h * h
                       : method_ == StepOptions::Trap ? 0.5 * h * h * h
                                                      : h * h * (h + hp) * (h + hp) / (2 * h + hp));
  double factor = factorOf(ratio, order);
  if (sampled_ < n_) {  // a straight line between two values
    const double line = worst(sampled_, n_, 1, 0.25 * h * h);
    ratio = std::max(ratio, line);
    factor = std::min(factor, factorOf(line, 1));
  }
  if (ratio > kReject && h > minStep_) {
    want_ = h * std::clamp(factor, 0.1, 0.5);
    reserve_ = 0.0;
    return false;
  }
  const double grown = h * std::clamp(factor, 0.3, kGrow);
  // A step that a stop cut short says nothing against the length that was wanted.
  next_ = h < 0.99 * want_ && factor >= 1.0 ? std::max(grown, want_) : grown;
  return true;
}

void StepControl::accept(double t) {
  std::vector<double>&i0 = i_[newSlope_], &i1 = before();
  if (h_ > 0.0) want_ = next_;
  if (points_ >= 3) reserve_ = 0.0;
  // The trapezoidal rule rings where a charge jumps unannounced: its slope turns at each point and
  // does not settle. A few steps of Gear 2 end it.
  if (method_ == StepOptions::Trap && points_ >= 3) {
    bool turns = false;
    for (size_t k = 0; k < n_; ++k) {
      const double d = i0[k] - i1[k];
      turns |= d * turn_[k] < 0.0 && std::fabs(d) > 0.5 * std::fabs(turn_[k]) &&
               std::fabs(d) > 10 * (slopeTol_[k] + o_.reltol * std::max(std::fabs(i0[k]), std::fabs(i1[k])));
    }
    ringing_ = turns ? ringing_ + 1 : 0;
    if (ringing_ >= 3) damped_ = 10, ringing_ = 0;
  } else if (damped_ > 0) {
    --damped_;
  }
  for (size_t k = 0; k < n_; ++k) {
    turn_[k] = i0[k] - i1[k];
    if (kind_[k] >= ChargeSite::Output) peak_[k] = std::max(peak_[k], std::fabs(q_[at(0)][k]));
  }
  for (size_t k = 0; k < n_; ++k)
    if (wrap_[k] != 0.0)
      for (std::vector<double>& v : q_) v[k] += wrap_[k];
  t_[at(0)] = t;
  hBefore_ = h_;
  head_ = (head_ + 1) % 4;
  newSlope_ = 1 - newSlope_;
  ++points_;
}

void StepControl::startShort(double from, double stop, double bound) {
  const double gap = stop - from;
  reserve_ = std::max(want_, reserve_);
  want_ = std::min({reserve_, maxStep_, std::max(bound, minStep_), 0.1 * gap});
  resolution_ = 64 * (std::nextafter(from, INFINITY) - from);
  long_ = short_ = std::min(std::max(kShort * want_, resolution_), 0.25 * gap);
  h_ = want_;
  solution_ = attempt_ = 0;
}

double StepControl::formShort() {
  if (solution_ == 0) std::ranges::copy(q_[at(1)], ref_.begin());
  return he_ = short_;
}

bool StepControl::settled() {
  const std::vector<double>&q = q_[at(0)], &i = i_[newSlope_];
  if (solution_ == 0) {  // the second goes on from the first
    std::ranges::copy(q, ref_.begin());
    solution_ = 1;
    return false;
  }
  // ref_: the first solution. Where a charge is further from its value at the point than its slope
  // explains, it jumped (a capacitor across a source) or moves faster than these steps show. Much
  // shorter ones tell: what jumps is as far away there.
  std::vector<double>& last = q_[at(1)];
  bool jumps = false;
  if (attempt_ < 2)
    for (size_t k = 0; k < n_; ++k) {
      const double excess = ref_[k] - last[k] - short_ * i[k];
      if (!(std::fabs(excess) > tolerance(k, ref_[k], last[k], i[k], i[k]))) continue;
      jumps = true;
      if (attempt_ == 1) last[k] = ref_[k] - short_ * i[k];
    }
  if (jumps) {
    solution_ = 0;
    short_ = ++attempt_ == 1 ? std::min(std::max(long_ * kShorter, resolution_), long_) : long_;
    return false;
  }
  settle();
  return true;
}

void StepControl::settle() {
  const std::vector<double>& i = i_[newSlope_];
  std::ranges::copy(i, first_.begin());
  std::ranges::copy(i, before().begin());
  std::ranges::fill(turn_, 0.0);
  points_ = 0;
  ringing_ = damped_ = 0;
  hBefore_ = 0.0;
  fresh_ = false;
}

}  // namespace vams
