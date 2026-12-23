// Correlated noise for an interface whose noise sources are independent (OSDI): there every
// entry of the noise table is a generator of its own between two nodes, so a noise call that
// reaches several branches (`I(a) <+ n; I(b) <+ c * n;`, LRM 4.6.4.4) would lose the
// correlation. Such a call gets a net of its own instead: I(N) <+ V(N) - n, and what read the
// call reads V(N). In the large signal V(N) is 0, as the call is.
#include <algorithm>
#include <map>

#include "amir_rebuild.h"

namespace vams {

uint32_t noiseNets(AmirModule& m, const std::function<Symbol(std::string_view)>& intern) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  std::vector<uint32_t> calls;
  for (uint32_t i = 0; i < n; ++i) {
    const AOp op = static_cast<AOp>(insts[i].op);
    if (op != AOp::CallN) continue;
    const Builtin b = static_cast<Builtin>(insts[i].a);
    if (b == Builtin::WhiteNoise || b == Builtin::FlickerNoise) calls.push_back(i);
  }
  if (calls.empty() || calls.size() > 64) return 0;

  // Which calls each value may depend on, through variables in memory and flows read back.
  std::vector<uint64_t> on(size_t(n) + 1, 0), memory(m.memory.size(), 0), keyed(m.keyed.size(), 0);
  std::map<std::pair<uint32_t, uint32_t>, uint64_t> branch;
  auto pairOf = [](uint32_t a, uint32_t b) { return std::pair(std::min(a, b), std::max(a, b)); };
  for (size_t k = 0; k < calls.size(); ++k) on[calls[k]] = uint64_t(1) << k;
  for (bool changed = true; changed;) {
    changed = false;
    auto grow = [&](uint64_t& to, uint64_t bits) {
      if ((to | bits) != to) to |= bits, changed = true;
    };
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = insts[i];
      const uint32_t traits = kAmirTraits[in.op];
      uint64_t bits = 0;
      if (traits & ir::kRefA) bits |= on[std::min(in.a, n)];
      if (traits & ir::kRefB) bits |= on[std::min(in.b, n)];
      if (traits & ir::kRefC) bits |= on[std::min(in.c, n)];
      switch (static_cast<AOp>(in.op)) {
        case AOp::Load: bits |= memory[in.a]; break;
        case AOp::Store: grow(memory[in.a], bits); break;
        case AOp::FlowProbe:
          if (auto it = branch.find(pairOf(in.a, in.b)); it != branch.end()) bits |= it->second;
          break;
        case AOp::FlowProbeKeyed: bits |= keyed[in.a]; break;
        case AOp::ContribFlow:
          if (bits) grow(branch[pairOf(in.a, in.b)], bits);
          break;
        case AOp::ContribKeyed: grow(keyed[in.a], bits); break;
        default: break;
      }
      grow(on[i], bits);
    }
  }

  // The places each call reaches: a pair of nets for a flow, a branch equation otherwise.
  std::vector<std::vector<uint64_t>> places(calls.size());
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = insts[i];
    uint32_t a = in.a, b = in.b;
    uint64_t kind = 0;
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow: break;
      case AOp::ContribPotential:
      case AOp::ContribIndirect: kind = 1; break;
      case AOp::ContribKeyed: kind = in.b ? 0 : 1, a = m.keyed[in.a].pos, b = m.keyed[in.a].neg; break;
      default: continue;
    }
    const auto [low, high] = pairOf(a, b);
    const uint64_t place = kind << 63 | uint64_t(low + 1) << 32 | (high + 1);
    for (size_t k = 0; k < calls.size(); ++k)
      if ((on[i] >> k & 1) && !std::ranges::contains(places[k], place)) places[k].push_back(place);
  }
  std::vector<uint32_t> netOf(n, kNone32);
  uint32_t added = 0;
  for (size_t k = 0; k < calls.size(); ++k) {
    if (places[k].size() < 2) continue;
    const ir::Inst& call = insts[calls[k]];
    std::string label = std::to_string(k);
    uint32_t cell = call.b;
    for (int skip = static_cast<Builtin>(call.a) == Builtin::FlickerNoise ? 2 : 1; skip > 0 && cell < n; --skip) cell = insts[cell].b;
    if (cell < n)
      if (const ir::Inst& text = insts[std::min(insts[cell].a, n - 1)]; static_cast<AOp>(text.op) == AOp::Const && text.type == Type::String) label = m.strings[static_cast<size_t>(m.consts[text.a])];
    netOf[calls[k]] = static_cast<uint32_t>(m.nets.size());
    m.nets.push_back(intern("noise(" + label + ")"));
    ++added;
  }
  if (added == 0) return 0;
  const uint32_t first = static_cast<uint32_t>(m.nets.size()) - added;
  // A call of ddx left in the module names its unknown by number: a branch flow's follows the nets.
  std::vector<uint8_t> unknownCell(n, 0);
  for (const ir::Inst& in : insts)
    if (static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx && in.b < n && insts[in.b].b < n) unknownCell[insts[in.b].b] = 1;
  auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, const uint32_t*) {
    if (i != 0) return;
    for (uint32_t net = first; net < first + added; ++net) nb.effect(AOp::ContribFlow, net, kNone32, nb.value(AOp::Potential, Type::Real, net, kNone32));
  };
  auto replace = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t a, uint32_t b, uint32_t c) -> uint32_t {
    if (unknownCell[i]) {
      const ir::Inst& cell = old.body.insts[i];
      const ir::Inst& number = old.body.insts[std::min(cell.a, n - 1)];
      if (static_cast<AOp>(number.op) != AOp::Const || old.consts[number.a] < first) return kNone32;
      return nb.value(AOp::Arg, cell.type, nb.constant(old.consts[number.a] + added, number.type), b, c, old.body.origin[i]);
    }
    if (netOf[i] == kNone32) return kNone32;
    const ir::Inst call = old.body.insts[i];
    const uint32_t origin = old.body.origin[i], id = nb.effect(AOp::CallN, a, b, c, origin);
    nb.inst(id).type = call.type;
    nb.inst(id).flags = call.flags;
    nb.effect(AOp::ContribFlow, netOf[i], kNone32, nb.value(AOp::Neg, Type::Real, id, kNone32, kNone32, origin), origin);
    return nb.value(AOp::Potential, Type::Real, netOf[i], kNone32, kNone32, origin);
  };
  rebuildAmir(m, after, replace, FpModel::Exact, size_t(n) + 8 * added);
  for (AmirModule& s : m.setup) s.nets = m.nets;
  return added;
}

}  // namespace vams
