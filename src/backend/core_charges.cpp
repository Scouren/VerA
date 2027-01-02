// `I <+ c * ddt(v)` with a c that depends on the bias, in a device of --emit=core: no charge is a function of the potentials
// there, and a derivative on its own would be an unknown more, whose "charge" is a potential that a simulator would hold to
// the tolerance of a charge. So the charge is kept from one accepted point to the next, as SPICE integrates such a
// capacitance:
//   q = q_before + c * (v - v_before),   I <+ ddt(q)
// Of a derivative that enters nothing but flow contributions which the card alone switches, each as a factor times it. Any
// other keeps its unknown.
#include <algorithm>
#include <map>

#include "../ir/amir_rebuild.h"
#include "core_limit.h"
#include "kernel/card_only.h"
#include "kernel/deps.h"

namespace vams::be {
namespace {

class ChargePaths {
 public:
  explicit ChargePaths(const AmirModule& module) : m(module), D(m, true), insts(m.body.insts) {}

  std::unique_ptr<AmirModule> make() {
    if (D.implicit == 0) return nullptr;
    find();
    if (terms.empty()) return nullptr;
    auto out = std::make_unique<AmirModule>(m);
    rebuild(*out);
    return out;
  }

 private:
  bool unfolded(uint32_t i) const {
    return static_cast<AOp>(insts[i].op) == AOp::Ddt && D.implicitOf[insts[i].b] != kNone32;
  }
  // Whether a derivative enters `v` other than as a sum of factors times it; those it enters, in `in`.
  bool linear(uint32_t v, std::vector<uint32_t>& in) const {
    const ir::Inst& i = insts[v];
    const auto none = [&](uint32_t x) {
      return !reached[x];
    };
    if (none(v)) return true;
    switch (static_cast<AOp>(i.op)) {
      case AOp::Ddt: in.push_back(v); return true;
      case AOp::Neg: return linear(i.a, in);
      case AOp::Add:
      case AOp::Sub: return linear(i.a, in) && linear(i.b, in);
      case AOp::Mul: return none(i.a) ? linear(i.b, in) : none(i.b) && linear(i.a, in);
      case AOp::Div: return none(i.b) && linear(i.a, in);
      default: return false;
    }
  }

  void find() {
    const uint32_t n = static_cast<uint32_t>(insts.size());
    reached.assign(n, 0);  // per value: made from a derivative that has an unknown
    for (bool more = true; more;) {
      more = false;
      for (uint32_t i = 0; i < n; ++i) {
        uint8_t now = unfolded(i);
        eachOperand(insts[i], [&](uint32_t v) { now |= reached[v]; });
        if (now && !reached[i] && static_cast<AOp>(insts[i].op) != AOp::Ddt) reached[i] = 1, more = true;
        if (unfolded(i) && !reached[i]) reached[i] = 1, more = true;
      }
    }
    CardOnly cardOnly(m);
    std::vector<uint8_t> loops(m.body.blocks.size(), 0);
    for (uint32_t k = 0; k < loops.size(); ++k)
      for (uint32_t before : m.body.blocks[k].pred)
        if (before != kNone32 && before >= k) std::fill(loops.begin() + k, loops.begin() + before + 1, uint8_t(1));
    std::vector<uint8_t> kept(n, 0);  // derivatives that keep their unknown
    std::vector<uint8_t> inside(n, 0);
    std::vector<std::pair<uint32_t, uint32_t>> found;  // (contribution, derivative)
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i) {
        const ir::Inst& in = insts[i];
        if (static_cast<AOp>(in.op) != AOp::ContribFlow || !reached[in.c]) continue;
        std::vector<uint32_t> of;
        bool reversed = false;
        const uint32_t flow = D.flowOf(in.a, in.b, &reversed);
        const bool whole = linear(in.c, of) && flow == kNone32 && !loops[k] && cardOnly.runs(k);
        if (!whole) {
          keepAll(in.c, kept);
          continue;
        }
        std::ranges::sort(of);
        of.erase(std::ranges::unique(of).begin(), of.end());
        for (uint32_t d : of) found.emplace_back(i, d);
        markTree(in.c, inside);
      }
    // A use outside the contributions' own expressions, or inside a derivative or a phi: it stays. (No kernel reads the
    // entries of the autodiff pass, nor what is computed for them alone.)
    std::vector<uint8_t> live(n, 0);
    for (uint32_t i = 0; i < n; ++i)
      if (const AOp op = static_cast<AOp>(insts[i].op);
          (kAmirTraits[insts[i].op] & ir::kRoot) && op != AOp::JacResist && op != AOp::JacReact)
        markLive(i, live);
    for (uint32_t i = 0; i < n; ++i) {
      if (inside[i] || !live[i] || static_cast<AOp>(insts[i].op) == AOp::ContribFlow) continue;
      eachOperand(insts[i], [&](uint32_t v) {
        if (reached[v]) keepAll(v, kept);
      });
    }
    for (const auto& [contribution, d] : found)
      if (!kept[d]) terms[contribution].push_back(d);
  }
  void markLive(uint32_t from, std::vector<uint8_t>& live) const {
    std::vector<uint32_t> work{from};
    while (!work.empty()) {
      const uint32_t x = work.back();
      work.pop_back();
      if (live[x]) continue;
      live[x] = 1;
      eachOperand(insts[x], [&](uint32_t y) { work.push_back(y); });
    }
  }
  void markTree(uint32_t v, std::vector<uint8_t>& inside) const {
    if (!reached[v] || inside[v]) return;
    inside[v] = 1;
    if (static_cast<AOp>(insts[v].op) != AOp::Ddt) eachOperand(insts[v], [&](uint32_t x) { markTree(x, inside); });
  }
  void keepAll(uint32_t v, std::vector<uint8_t>& kept) const {
    std::vector<uint32_t> work{v};
    std::vector<uint8_t> seen(insts.size(), 0);
    while (!work.empty()) {
      const uint32_t x = work.back();
      work.pop_back();
      if (seen[x] || !reached[x]) continue;
      seen[x] = 1;
      if (unfolded(x)) kept[x] = 1;
      if (static_cast<AOp>(insts[x].op) != AOp::Ddt) eachOperand(insts[x], [&](uint32_t y) { work.push_back(y); });
    }
  }

  void rebuild(AmirModule& out) {
    std::map<uint32_t, uint32_t> before;                        // per derivative: the variable of its operand
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> charges;  // per contribution and derivative: that of its charge
    auto variable = [&] {
      out.memory.push_back({m.name, Type::Real, out.memoryCells(), 1, {}});
      out.core.carried.push_back(static_cast<uint32_t>(out.memory.size() - 1));
      return static_cast<uint32_t>(out.memory.size() - 1);
    };
    for (const auto& [contribution, of] : terms)
      for (uint32_t d : of) {
        if (!before.contains(d)) before[d] = variable();
        charges[{contribution, d}] = variable();
      }
    std::map<uint32_t, uint32_t> loaded;  // per variable: its value at the start
    auto after = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* remap) {
      if (i == 0) {
        for (const auto& [d, v] : before) loaded[v] = nb.value(AOp::Load, Type::Real, v);
        for (const auto& [c, v] : charges) loaded[v] = nb.value(AOp::Load, Type::Real, v);
      }
      const auto at = terms.find(i);
      if (at == terms.end()) return;
      const uint32_t origin = old.body.origin[i];
      for (uint32_t d : at->second) {
        const uint32_t q = charges.at({i, d}), v = before.at(d), operand = remap[insts[d].a];
        auto value = [&](AOp op, uint32_t a, uint32_t b) {
          return nb.value(op, Type::Real, a, b, kNone32, origin);
        };
        const uint32_t moved = value(AOp::Sub, operand, loaded[v]);
        const uint32_t charge =
            value(AOp::Add, loaded[q], value(AOp::Mul, factor(nb, insts[i].c, d, remap, origin), moved));
        nb.effect(AOp::Store, q, kNone32, charge, origin);
        nb.effect(AOp::Store, v, kNone32, operand, origin);
        nb.effect(AOp::ContribFlow, insts[i].a, insts[i].b, value(AOp::Ddt, charge, out.numStates++), origin);
      }
    };
    auto replace = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, uint32_t, uint32_t) {
      return before.contains(i) ? nb.zero() : kNone32;
    };
    rebuildAmir(out, after, replace, FpModel::Exact, insts.size() + 16 * charges.size());
  }
  // What the derivative `d` is multiplied by in the value `v` of the old module.
  uint32_t factor(AmirBuilder& nb, uint32_t v, uint32_t d, const uint32_t* remap, uint32_t origin) const {
    if (v == d) return nb.constant(1.0, Type::Real);
    const ir::Inst& i = insts[v];
    if (!reached[v] || static_cast<AOp>(i.op) == AOp::Ddt) return nb.zero();
    auto value = [&](AOp op, uint32_t a, uint32_t b = kNone32) {
      return nb.value(op, Type::Real, a, b, kNone32, origin);
    };
    auto of = [&](uint32_t x) {
      return factor(nb, x, d, remap, origin);
    };
    switch (static_cast<AOp>(i.op)) {
      case AOp::Neg: return value(AOp::Neg, of(i.a));
      case AOp::Add:
        return !contains(i.a, d) ? of(i.b) : !contains(i.b, d) ? of(i.a) : value(AOp::Add, of(i.a), of(i.b));
      case AOp::Sub:
        return !contains(i.a, d)   ? value(AOp::Neg, of(i.b))
               : !contains(i.b, d) ? of(i.a)
                                   : value(AOp::Sub, of(i.a), of(i.b));
      case AOp::Mul: return reached[i.a] ? value(AOp::Mul, of(i.a), remap[i.b]) : value(AOp::Mul, remap[i.a], of(i.b));
      default: return value(AOp::Div, of(i.a), remap[i.b]);  // Div
    }
  }
  bool contains(uint32_t v, uint32_t d) const {
    if (v == d) return true;
    if (!reached[v] || static_cast<AOp>(insts[v].op) == AOp::Ddt) return false;
    bool in = false;
    eachOperand(insts[v], [&](uint32_t x) { in = in || contains(x, d); });
    return in;
  }

  const AmirModule& m;
  const CfgDeps D;
  const std::vector<ir::Inst>& insts;
  std::vector<uint8_t> reached;
  std::map<uint32_t, std::vector<uint32_t>> terms;  // per contribution: the derivatives whose charge it gets
};

}  // namespace

std::unique_ptr<AmirModule> withChargePaths(const AmirModule& m) {
  return ChargePaths(m).make();
}

}  // namespace vams::be
