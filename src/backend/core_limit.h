// What a device of --emit=core does otherwise than the module says it: its limits (which unknowns `limit` moves, and where a
// cold start begins, `seed`), and capacitances times a rate (core_charges.cpp).
#pragma once
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "llvm_unit.h"
#include "vams/ir/limit_plan.h"

namespace vams::be {

struct CoreLimits {
  std::vector<LimitStep> plan;   // the same as `steps`
  std::string steps, seedSteps;  // IR: calls of core_limit_entries.h, on %x, %cur, %old, %args; on %s, %args
  uint64_t seeds = 0;            // the unknowns that `seed` sets
  uint32_t sites = 0;
  std::vector<GpuGap> dropped;  // the calls that limit nothing, and why
};
// `unknownOf`: per node its unknown; `unknowns`: how many, which is also the number of ground here.
CoreLimits planCoreLimits(const AmirModule& m, std::span<const uint8_t> unknownOf, uint32_t unknowns,
                          uint32_t terminals);

// The module with charges that are kept from point to point for `c * ddt(v)`; null: it has none of the kind.
std::unique_ptr<AmirModule> withChargePaths(const AmirModule& m);

}  // namespace vams::be
