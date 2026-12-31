// The plan of $limit (ir/limit_plan.h) as calls of core_limit_entries.h.
#include "core_limit.h"

#include <format>

namespace vams::be {

CoreLimits planCoreLimits(const AmirModule& m, std::span<const uint8_t> unknownOf, uint32_t unknowns,
                          uint32_t terminals) {
  LimitPlan plan = planLimits(m, unknownOf, unknowns, terminals);
  CoreLimits out{.seeds = plan.seeds, .sites = plan.sites};
  auto sign = [](double direction) {
    return direction < 0.0 ? "-1.0" : "1.0";
  };
  for (const LimitStep& s : plan.steps) {
    if (s.kind == LimitStep::Clamp) {
      out.steps += std::format(
          "  call void @core.clamp(ptr %x, ptr %old, ptr %args, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i64 {}, double "
          "{})\n",
          s.algorithm, s.first, s.second, s.site, s.sign, s.moved, sign(s.direction));
      continue;
    }
    out.steps += s.kind == LimitStep::Ladder ? "  call void @core.ladder(ptr %x, ptr %old, ptr %args, "
                                             : "  call void @core.rung(ptr %x, ptr %cur, ptr %old, ptr %args, ";
    out.steps += std::format("i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, i32 {})\n", s.first, s.source,
                             s.drain, s.sourceSite, s.drainSite, s.channelSite, s.sign, s.channelSign);
  }
  for (const SeedStep& s : plan.starts)
    out.seedSteps +=
        std::format("  call void @core.start(ptr %s, ptr %args, i32 {}, i32 {}, i32 {}, i32 {}, i32 {}, double {})\n",
                    s.node, s.from, s.site, s.argument, s.sign, sign(s.direction));
  for (LimitPlan::Dropped& d : plan.dropped) out.dropped.push_back({std::move(d.what), d.origin});
  out.plan = std::move(plan.steps);
  return out;
}

}  // namespace vams::be
