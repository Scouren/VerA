// What sema, the filters of the run time (src/sim/filters.cpp) and the runner decide alike.
#pragma once
#include <cmath>
#include <limits>
#include <string_view>

namespace vams::sim {

// Whether `sum` is 0 but for the rounding of its terms, the sum of whose absolute values is `size`: 1 - 0.3 - 0.7.
// (The coefficients of a Z filter's polynomial add up to its value at z = 1.)
inline bool isRoundingOf(double sum, double size) {
  return std::fabs(sum) <= 16 * std::numeric_limits<double>::epsilon() * size;
}

// The nets sema adds for the value of an idt without an initial condition and of a filter with a pole at DC
// (Analyzer::ownUnknown): their names begin with these.
inline constexpr std::string_view kIdtNet = "idt$", kLaplaceNet = "laplace$", kZiNet = "zi$";
inline bool isFilterNet(std::string_view name) {
  return name.starts_with(kLaplaceNet) || name.starts_with(kZiNet);
}
inline bool isOwnNet(std::string_view name) {
  return name.starts_with(kIdtNet) || isFilterNet(name);
}

}  // namespace vams::sim
