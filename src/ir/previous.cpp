// $prev(e), a function of VerA 0.23's: the value of e at the last accepted point; 0 before the first. Not in the LRM.
//
// A variable of the module's memory for every value that is asked for: loaded at the start of an evaluation, stored where
// the value is computed. Not where the call stands: `if (started == 0) q = c; else q = q + $prev(c) * ...` asks at the
// second point for what the first one computed without the call. What follows from the card and the temperature is its
// own past, and has no variable.
#include <algorithm>
#include <unordered_map>

#include "amir_rebuild.h"
#include "from_card.h"

namespace vams {

void lowerPrevious(AmirModule& m, std::span<const Symbol> names) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  auto asked = [&](uint32_t i) {  // the argument of a call of $prev, else kNone32
    return static_cast<AOp>(insts[i].op) == AOp::CallN && static_cast<Builtin>(insts[i].a) == Builtin::Prev
               ? insts[insts[i].b].a
               : kNone32;
  };
  FromCard fromCard{m};
  std::unordered_map<uint32_t, uint32_t> memoryOf;  // per value: its variable
  std::vector<uint32_t> behind(n, kNone32);  // per instruction: the variable stored behind it, the first of a list
  std::vector<std::pair<uint32_t, uint32_t>> list;  // (the value, the next one behind the same instruction)
  const uint32_t first = static_cast<uint32_t>(m.memory.size());
  for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
    for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i)
      if (const uint32_t v = asked(i); v != kNone32 && !fromCard(v) &&
                                       memoryOf.try_emplace(v, first + static_cast<uint32_t>(memoryOf.size())).second) {
        m.memory.push_back({names[std::min(memoryOf.size(), names.size()) - 1], Type::Real, m.memoryCells(), 1, {}});
        uint32_t at = v;  // phis stand together at the head of their block
        while (static_cast<AOp>(insts[at].op) == AOp::Phi && static_cast<AOp>(insts[at + 1].op) == AOp::Phi) ++at;
        list.emplace_back(v, behind[at]);
        behind[at] = static_cast<uint32_t>(list.size() - 1);
      }
  std::vector<uint32_t> loads(list.size(), kNone32);
  auto after = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* remap) {
    if (i == 0)
      for (uint32_t k = 0; k < loads.size(); ++k) loads[k] = nb.value(AOp::Load, Type::Real, first + k);
    for (uint32_t k = behind[i]; k != kNone32; k = list[k].second)
      nb.effect(AOp::Store, first + k, kNone32, remap[list[k].first], old.body.origin[i]);
  };
  auto replace = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, uint32_t b, uint32_t) {
    const uint32_t v = asked(i);
    if (v == kNone32) return kNone32;
    const auto k = memoryOf.find(v);
    return k == memoryOf.end() ? nb.inst(b).a : loads[k->second - first];
  };
  rebuildAmir(m, after, replace, FpModel::Exact, size_t(n) + 2 * list.size());
}

}  // namespace vams
