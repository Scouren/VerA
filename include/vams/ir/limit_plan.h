// $limit (LRM 9.17.3) of a device that is given a point of unknowns, not a value per call: which nodes the calls move, in which order,
// and where a cold start begins. --emit=core writes the plan as IR (backend/core_limit.cpp, backend/straight/limit.cpp); `vera --run`
// computes it for `//! limit` and `//! seed` (limitPoint, seedPoint).
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "vams/ir/amir.h"

namespace vams {

enum LimitAlgorithm : uint32_t { kPnjlim, kFetlim, kLimvds, kSteplim, kPnjlimds, kFetlimds };
// One clamp of the plan, on unknowns; the number of ground is that of the unknowns.
struct LimitStep {
  enum Kind : uint8_t { Clamp, Ladder, Rung } kind;
  uint32_t first = 0, second = 0;  // the branch; a ladder's gate, a rung's bulk
  uint32_t sign = 0;               // which argument of a site, from 1; 0: none
  // A clamp:
  uint32_t algorithm = 0, site = 0;
  uint64_t moved = 0;  // the unknowns that go along
  double direction = 1.0;
  // A ladder and a rung:
  uint32_t source = 0, drain = 0, sourceSite = 0, drainSite = 0, channelSite = 0, channelSign = 0;
};
// A node of a cold start: `argument` of a call, in the frame of its sign, above or below the node `from`.
struct SeedStep {
  uint32_t node = 0, from = 0, site = 0, argument = 0, sign = 0;
  double direction = 1.0;
};
struct LimitPlan {
  struct Dropped {
    std::string what;
    uint32_t origin = 0;
  };
  std::vector<LimitStep> steps;
  std::vector<SeedStep> starts;
  uint64_t seeds = 0;            // the unknowns that a cold start sets
  uint32_t sites = 0;            // calls of $limit
  std::vector<Dropped> dropped;  // the calls that limit nothing, and why
};
// `unknownOf`: per net its unknown; `unknowns`: how many (at most 63), which is also the number of ground here; `terminals`: how many of
// the first are ports.
LimitPlan planLimits(const AmirModule& m, std::span<const uint8_t> unknownOf, uint32_t unknowns, uint32_t terminals);

// Of each call: 1 where it ran, then its arguments behind the name.
using LimitArguments = std::vector<std::array<double, 5>>;
// The point that the calls make of the iterate `now` after the point `before`, both with ground (0) behind the unknowns.
std::vector<double> limitPoint(const LimitPlan& plan, const LimitArguments& args, std::span<const double> now,
                               std::span<const double> before);
// The unknowns (and ground) of a cold start; those that are not in `plan.seeds` are 0.
std::vector<double> seedPoint(const LimitPlan& plan, const LimitArguments& args, uint32_t unknowns);

}  // namespace vams
