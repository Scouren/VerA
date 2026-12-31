// What a device of --emit=core does otherwise than the module says it: its limits (which unknowns `limit` moves, and where a
// cold start begins, `seed`), and capacitances times a rate (core_charges.cpp).
#pragma once
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "llvm_unit.h"

namespace vams::be {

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

struct CoreLimits {
  std::vector<LimitStep> plan;   // the same as `steps`
  std::string steps, seedSteps;  // IR: calls of core_limit_entries.h, on %x, %cur, %old, %args; on %s, %args
  uint64_t seeds = 0;            // the unknowns that `seed` sets
  uint32_t sites = 0;
  bool pnjlim = false;          // the logarithm is needed
  std::vector<GpuGap> dropped;  // the calls that limit nothing, and why
};
// `unknownOf`: per node its unknown; `unknowns`: how many, which is also the number of ground here.
CoreLimits planCoreLimits(const AmirModule& m, std::span<const uint8_t> unknownOf, uint32_t unknowns,
                          uint32_t terminals);

// The module with charges that are kept from point to point for `c * ddt(v)`; null: it has none of the kind.
std::unique_ptr<AmirModule> withChargePaths(const AmirModule& m);

}  // namespace vams::be
