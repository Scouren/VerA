// The events of a module that --emit=core has no place for, taken out where nothing is lost by it (coreModule, codegen.h).
#include <algorithm>
#include <format>
#include <memory>

#include "kernel/card_only.h"
#include "vams/backend/codegen.h"
#include "vams/sema/systasks.h"

namespace vams {
namespace {

// What an event decides: the instructions with an effect that run by it, and the phis behind it that choose by it.
struct Decided {
  std::vector<uint32_t> effects, phis;
};

Decided decidedBy(const AmirModule& m, be::ControlDeps& on, uint32_t event) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  std::vector<uint8_t> branch(m.body.blocks.size(), 0);
  for (uint32_t k = 0; k < branch.size(); ++k) {
    const ir::Inst& last = insts[m.body.blocks[k].first + m.body.blocks[k].count - 1];
    branch[k] = static_cast<AOp>(last.op) == AOp::CondBr && last.a == event;
  }
  auto runsBy = [&](uint32_t block) {
    return std::ranges::any_of(on.of(block), [&](uint32_t a) { return branch[a] != 0; });
  };
  Decided out;
  for (uint32_t k = 0; k < branch.size(); ++k) {
    const ir::Block& b = m.body.blocks[k];
    const bool own = runsBy(k);
    bool chooses = false;
    for (uint32_t from : b.pred) chooses = chooses || (from != kNone32 && !own && (branch[from] != 0 || runsBy(from)));
    for (uint32_t i = b.first; i < b.first + b.count; ++i) {
      const ir::Inst& in = insts[i];
      if (static_cast<AOp>(in.op) == AOp::Phi) {
        if (chooses) out.phis.push_back(i);
        continue;
      }
      const uint8_t flags = kAmirOps[in.op].flags;
      const bool text =
          static_cast<AOp>(in.op) == AOp::SysTask && info(static_cast<SysTask>(in.a)).kind == SysTaskKind::Display;
      if (own && !(flags & (ir::Pure | ir::Term)) && !text && static_cast<AOp>(in.op) != AOp::CallN)
        out.effects.push_back(i);
    }
  }
  return out;
}

}  // namespace

std::unique_ptr<AmirModule> coreModule(const AmirModule& m, std::vector<GpuGap>& told) {
  std::unique_ptr<AmirModule> out;
  std::unique_ptr<be::ControlDeps> on;
  std::vector<uint8_t> settled;
  const std::vector<ir::Inst>& insts = m.body.insts;
  size_t firstTimer = told.size();
  std::vector<uint8_t> elsewhere(insts.size(), 0);  // read by something else than a branch
  for (const ir::Inst& in : insts)
    if (static_cast<AOp>(in.op) != AOp::CondBr) eachOperand(in, [&](uint32_t v) { elsewhere[v] = 1; });
  for (uint32_t i = 0; i < insts.size(); ++i) {
    if (static_cast<AOp>(insts[i].op) != AOp::CallOp || elsewhere[i]) continue;
    const Builtin b = static_cast<Builtin>(insts[i].a);
    const bool initial = b == Builtin::InitialStep && insts[i].b == kNone32;
    if (b != Builtin::Timer && !initial) continue;
    if (!on) on = std::make_unique<be::ControlDeps>(m.body), settled = be::settledPhis(m, true, true);
    const Decided what = decidedBy(m, *on, i);
    // `@(initial_step) x = f(card);`, and nothing else assigns x: every evaluation may. A timer that does nothing but be there
    // asks the host for a point at its times.
    if (!what.effects.empty() ||
        (initial ? !std::ranges::all_of(what.phis, [&](uint32_t p) { return settled[p] != 0; }) : !what.phis.empty()))
      continue;
    if (!out) out = std::make_unique<AmirModule>(m);
    out->body.insts[i] = ir::Inst{static_cast<uint8_t>(AOp::Const),          insts[i].type, 0,
                                  static_cast<uint32_t>(out->consts.size()), kNone32,       kNone32};
    out->consts.push_back(initial ? 1.0 : 0.0);
    if (!initial) told.push_back({"timer", i < m.body.origin.size() ? m.body.origin[i] : 0});
  }
  // One of them is named, and how many more there are.
  if (const size_t timers = told.size() - firstTimer; timers > 1) {
    told[firstTimer].what = std::format(" (and of {} more)", timers - 1);
    told.resize(firstTimer + 1);
  } else if (timers == 1) {
    told[firstTimer].what.clear();
  }
  return out;
}

}  // namespace vams
