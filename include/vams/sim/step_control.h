// The step controller of the runners' transients (`//! tolerance`): how long the next step is, how
// the derivatives of the charges are formed over it, and whether its error was small enough. Plain
// arithmetic on arrays, one entry per site: it knows no device and no runner.
//
// Every method has one form, dq/dt = (q - q*) / he, so a model that computes backward Euler's
// (q - q_n) / h computes any of them: it is given q* for q_n and he for h.
//
//   backward Euler            he = h               q* = q_n
//   trapezoidal               he = h / 2           q* = q_n + he i_n   (i: the accepted derivative)
//   Gear 2, r = h / h_before  he = h(1+r)/(1+2r)   q* = q_n + he (r^2 / (h(1+r))) (q_n - q_n-1)
//
// An integral y = y* + he x is the same relation read the other way.
//
// The error of a step is estimated per site from the divided difference one order above the method's, over the
// accepted points since the last restart. A restart (the start, a discontinuity) forgets the points before it;
// the point itself counts twice, by its value and by the slope just after it. Those two come from solutions a
// very short time later (see `after`) that nobody sees.
//
// Part of `vamssim`: the standard library only.
#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/charge_site.h"

namespace vams {

struct StepOptions {  // `//! tolerance`
  bool on = false;
  double reltol = 1e-3;
  double trtol = 1.0;     // of the estimated error
  double chgtol = 1e-14;  // coulombs, for a flow tolerance of 1 pA; in proportion for another
  double maxStep = 0.0;   // 0: a 50th of the transient
  double minStep = 0.0;   // 0: 1e-15 of its end
  enum Method : uint8_t { Trap, Gear, Euler } method = Trap;
  bool gridText = false;  // only the points of the grid are printed
};
// The operands of `//! tolerance`. False: `why` says what is wrong.
bool parseTolerance(std::string_view text, StepOptions& to, std::string& why);

// Where a step ends that has an event in it. The device asks for the time at which a straight line from the last point to this one comes to
// the level. Where the value stands still behind the event (a slew that ends within the step) each such time is hardly nearer than the one
// before, and one just behind the last point can be that point, rounded: then it is half of the step, which has the event in it or ends
// before it. `to`, and the step stands, where the event cannot be told from its end or no double lies inside it, whatever tolerance is asked.
class StepCut {
 public:
  static constexpr int kMost = 64;  // ... one after the other: as often as a time can be halved
  double at(double from, double to, double asked) {
    const bool slow = !(asked > from) || to - asked > 0.5 * gap_;
    gap_ = to - asked;
    const double end = slow ? from + 0.5 * (to - from) : asked;
    return end > from && end < to ? end : to;
  }

 private:
  double gap_ = std::numeric_limits<double>::infinity();
};

class StepControl {
 public:
  // A transient from its first point on. `sites` is the device's (chargeSites), sorted by kind.
  void begin(const StepOptions& options, std::span<const ChargeSite> sites, double first, double last);
  bool on() const { return on_; }

  // ---- the step ----
  double reltol() const { return o_.reltol; }
  double minStep() const { return minStep_; }
  // Where the step from `from` ends, on the way to `stop`; `bound`: $bound_step's.
  double propose(double from, double stop, double bound);
  // For a step of h: what the derivatives divide by, and in `history()` each site's q*.
  double form(double h);
  double formEuler(double h);  // ... one step of backward Euler from the last point, whatever comes before
  std::span<const double> history() const { return ref_; }
  bool euler() const { return method_ == StepOptions::Euler; }

  // ---- its solution ----
  // The device writes the charges and slopes of the solution here (Device::charges), then
  // `solved` completes them.
  std::span<double> charge() { return q_[at(0)]; }
  std::span<double> slope() { return i_[newSlope_]; }
  void solved();
  // Is the error of the step small enough? Sets the length of the next one, or of the next attempt.
  bool judge();
  void failed() { want_ = h_ / 8, reserve_ = 0.0; }  // no solution: a shorter step
  bool tooShort() const { return want_ < minStep_; }
  bool smooth() const { return points_ >= 2; }  // the last two points say where the next one goes
  // The solution is a point of the transient.
  void accept(double t);

  // ---- a restart ----
  void restart() { fresh_ = true; }  // at the last accepted point
  bool fresh() const { return fresh_; }
  // The solutions a restart asks for: at the point plus after(), each over formShort() from the one
  // before, until `settled` says no more are wanted.
  void startShort(double from, double stop, double bound);
  double after() const { return short_ * (solution_ + 1); }
  double formShort();  // as form()
  bool settled();      // takes the solution (after `solved`)
  void settle();       // ... or goes on without: the slopes of the last one

 private:
  std::span<double> aged(int k) { return q_[at(k)]; }
  int at(int age) const { return (head_ + 4 - age) % 4; }  // age 0: the solution in work, 1: the last accepted point
  std::vector<double>& before() { return i_[1 - newSlope_]; }  // the slopes at the last accepted point
  double tolerance(size_t k, double q0, double q1, double i0, double i1) const;
  using Weights = std::array<double, 5>;  // of the values by age, and of the slope after the restart
  Weights difference(int order) const;

  StepOptions o_;
  bool on_ = false;
  size_t n_ = 0, sampled_ = 0;  // the sites; the first of those of kind Sampled, which come last
  std::vector<ChargeSite::Kind> kind_;
  std::vector<double> slopeTol_, valueTol_;  // per site: of the derivative (times the step), of the value
  std::array<std::vector<double>, 4> q_;     // the values by age, turned by head_
  std::array<std::vector<double>, 2> i_;     // slopes: of the last accepted point, and of the solution in work
  std::vector<double> first_;                // ... just after the restart
  std::vector<double> peak_;                 // the largest value so far, of what has no slope
  std::vector<double> turn_;                 // the last change of each slope (the trapezoidal rule's ringing)
  std::vector<double> ref_;                  // q*
  std::vector<double> wrap_;                 // what a modulus or a reset added to the integral of the solution in work
  std::array<double, 4> t_{};                // the times, as q_
  int head_ = 0, newSlope_ = 1;
  uint32_t points_ = 0;  // accepted since the restart
  double h_ = 0.0, he_ = 0.0, hBefore_ = 0.0, want_ = 0.0, next_ = 0.0;
  // the length wanted before a restart, for the next one if a stop comes at once
  double reserve_ = 0.0;
  double maxStep_ = 0.0, minStep_ = 0.0;
  StepOptions::Method method_ = StepOptions::Euler;  // of the step in work
  int ringing_ = 0, damped_ = 0;                     // points in a row whose slopes turned; steps of Gear 2 left for it
  bool fresh_ = true;
  // The short solutions of a restart.
  double short_ = 0.0, long_ = 0.0, resolution_ = 0.0;
  int solution_ = 0, attempt_ = 0;
};

}  // namespace vams
