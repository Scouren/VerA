// What a device integrates over time, one entry per call site: what a step controller
// (step_control.h) needs to know of it, and how a device whose sites have their state in the
// arrays of runtime/vams_sim.h reads and sets them.
#pragma once
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

#include "vams_sim.h"

namespace vams {

struct ChargeSite {
  enum Kind : uint8_t {
    Charge,    // ddt: the operand is the charge; `abstol` is of the derivative
    Integral,  // idt, idtmod: the output, whose slope is the operand; `abstol` is of the output
    // What the device integrates or remembers by itself: only its error is judged.
    Output,   // laplace_*: the output (trapezoidal steps as the runner's own)
    Sampled,  // absdelay: the input, between whose values the output is a straight line
  } kind = Charge;
  uint32_t state = 0;   // the site's number in the device
  double abstol = 0.0;  // 0: not known
};

// The values and slopes of the last evaluation. A charge has no slope of its own (NaN: the difference), and none
// that was not evaluated has a value (NaN: it keeps its last). True: an integral was set to its initial condition,
// or let go from it, which it was not at the accepted point.
inline bool readCharges(std::span<const ChargeSite> sites, const double* next, const double* prev,
                        const vams_op_state* ops, const vams_op_state* accepted, std::span<double> q,
                        std::span<double> slope) {
  bool reset = false;
  for (size_t k = 0; k < sites.size(); ++k) {
    const uint32_t s = sites[k].state;
    if (sites[k].kind == ChargeSite::Charge) {
      q[k] = next[s] == prev[s] ? NAN : next[s];  // an evaluation that passes the site by leaves what it began with
      slope[k] = NAN;
    } else {
      const bool held = ops[s].flags & VAMS_OP_RESET;
      reset |= held != ((accepted[s].flags & VAMS_OP_RESET) != 0);
      q[k] = !ops[s].valid                          ? NAN
             : sites[k].kind != ChargeSite::Sampled ? ops[s].a
             : ops[s].hist_len                      ? ops[s].hist[ops[s].hist_len - 1]
                                                    : NAN;
      slope[k] = sites[k].kind != ChargeSite::Integral ? NAN : held ? 0.0 : ops[s].b;
    }
  }
  return reset;
}
// What the next evaluations integrate from.
inline void writeHistory(std::span<const ChargeSite> sites, std::span<const double> from, double* prev,
                         vams_op_state* accepted) {
  for (size_t k = 0; k < sites.size(); ++k) {
    const uint32_t s = sites[k].state;
    if (sites[k].kind == ChargeSite::Charge)
      prev[s] = from[k];
    else if (sites[k].kind == ChargeSite::Integral)
      accepted[s].a = from[k];
    else if (sites[k].kind == ChargeSite::Sampled)
      accepted[s].retry_at = from[k];
  }
}

}  // namespace vams
