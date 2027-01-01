#include "vams/ir/control_deps.h"

#include <algorithm>

#include "vams/sema/systasks.h"

namespace vams {

ControlDeps::ControlDeps(const ir::Body& b) : body(b), pdom(b, true) {
  const uint32_t nb = static_cast<uint32_t>(b.blocks.size());
  direct.assign(nb, {});
  memo.assign(nb, {});
  done.assign(nb, 0);
  for (uint32_t s = 0; s < nb; ++s)
    for (uint32_t a : b.blocks[s].pred) {  // edge a -> s
      if (a == kNone32 || a >= nb) continue;
      uint32_t stop = pdom.idom[a];
      for (uint32_t v = s; v != kNone32 && v != stop && v < nb && pdom.reached(v); v = pdom.idom[v])
        if (!std::ranges::contains(direct[v], a)) direct[v].push_back(a);
    }
}

const std::vector<uint32_t>& ControlDeps::of(uint32_t blk) {
  if (done[blk]) return memo[blk];
  done[blk] = 1;
  std::vector<uint32_t> out, todo = direct[blk];
  while (!todo.empty()) {
    uint32_t a = todo.back();
    todo.pop_back();
    if (std::ranges::contains(out, a)) continue;
    out.push_back(a);
    for (uint32_t c : direct[a]) todo.push_back(c);
  }
  memo[blk] = std::move(out);
  return memo[blk];
}

// $display and its kind, $info and $warning.
static bool onlyPrints(const ir::Inst& in) {
  if (static_cast<AOp>(in.op) != AOp::SysTask) return false;
  const SysTask t = static_cast<SysTask>(in.a);
  return info(t).kind == SysTaskKind::Display || t == SysTask::Info || t == SysTask::Warning;
}

Decided decidedBy(const AmirModule& m, ControlDeps& on, uint32_t event) {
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
      if (own && !(flags & (ir::Pure | ir::Term)) && static_cast<AOp>(in.op) != AOp::CallN)
        (onlyPrints(in) ? out.texts : out.effects).push_back(i);
    }
  }
  return out;
}

std::vector<uint8_t> readElsewhere(const AmirModule& m) {
  std::vector<uint8_t> is(m.body.insts.size(), 0);
  for (const ir::Inst& in : m.body.insts)
    if (static_cast<AOp>(in.op) != AOp::CondBr) eachOperand(in, [&](uint32_t v) { is[v] = 1; });
  return is;
}

}  // namespace vams
