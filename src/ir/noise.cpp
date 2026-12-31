// The structure of the noise generators (noise.h).
#include "vams/ir/noise.h"

#include <cctype>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace vams {

namespace {

using Key = NoiseStructure::Key;

// The branch a contribution goes to.
std::optional<Key> keyOf(const AmirModule& m, const ir::Inst& in) {
  switch (static_cast<AOp>(in.op)) {
    case AOp::ContribFlow: return Key{true, in.a, in.b};
    case AOp::ContribPotential: return Key{false, in.a, in.b};
    case AOp::ContribKeyed: return Key{in.b != 0, m.keyed[in.a].pos, m.keyed[in.a].neg};
    default: return std::nullopt;
  }
}
bool isNoise(const ir::Inst& in) {
  if (static_cast<AOp>(in.op) != AOp::CallN) return false;
  switch (static_cast<Builtin>(in.a)) {
    case Builtin::WhiteNoise:
    case Builtin::FlickerNoise:
    case Builtin::NoiseTable:
    case Builtin::NoiseTableLog: return true;
    default: return false;
  }
}

// Walks from every contribution back to the noise calls it depends on.
class NoiseWalk {
 public:
  NoiseWalk(const AmirModule& module, NoiseStructure& structure)
      : m(module),
        plan(structure),
        insts(module.body.insts),
        sourceAt(insts.size(), kNone32),
        seen(insts.size(), kNone32),
        storesOf(module.memory.size()) {
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (static_cast<AOp>(insts[i].op) == AOp::Store && insts[i].a < storesOf.size())
        storesOf[insts[i].a].push_back(i);
  }
  void run() {
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (const std::optional<Key> key = keyOf(m, insts[i])) from(insts[i].c, i, *key);
    if (plan.sources.empty()) return;
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (const std::optional<Key> key = keyOf(m, insts[i]))
        if (auto it = keyAt.find(named(*key)); it != keyAt.end()) plan.keyOf[i] = it->second;
  }

 private:
  static std::tuple<bool, uint32_t, uint32_t> named(const Key& k) { return {k.flow, k.pos, k.neg}; }

  // Whether contribution `c` is part of the flow that probe `p` reads: what flows through a branch is what is contributed to it.
  static bool feeds(const ir::Inst& c, const ir::Inst& p) {
    if (static_cast<AOp>(p.op) == AOp::FlowProbeKeyed)
      return static_cast<AOp>(c.op) == AOp::ContribKeyed && c.a == p.a && c.b != 0;
    return static_cast<AOp>(c.op) == AOp::ContribFlow && ((c.a == p.a && c.b == p.b) || (c.a == p.b && c.b == p.a));
  }

  void from(uint32_t v, uint32_t contribution, const Key& key) {
    if (v == kNone32 || v >= insts.size() || seen[v] == contribution) return;
    seen[v] = contribution;
    const ir::Inst& in = insts[v];
    if (isNoise(in)) return generator(v, key);
    if (static_cast<AOp>(in.op) == AOp::FlowProbe || static_cast<AOp>(in.op) == AOp::FlowProbeKeyed) {
      for (const ir::Inst& c : insts)
        if (feeds(c, in))
          from(c.c, contribution, key);  // `I(d) <+ 3 * I(nb)`: the generators of `nb`, correlated (LRM 4.6.4.6)
      return;
    }
    if (static_cast<AOp>(in.op) == AOp::Load) {
      for (uint32_t store : storesOf[in.a]) from(insts[store].c, contribution, key);
      return;
    }
    const ir::OpInfo& oi = kAmirOps[in.op];
    const bool argument = static_cast<AOp>(in.op) == AOp::Arg;
    if (argument || oi.a == ir::Operand::V) from(in.a, contribution, key);
    if (argument || oi.b == ir::Operand::V || oi.b == ir::Operand::O) from(in.b, contribution, key);
    if (!argument && oi.c == ir::Operand::V) from(in.c, contribution, key);
  }
  void generator(uint32_t call, const Key& key) {
    if (sourceAt[call] == kNone32) {
      sourceAt[call] = static_cast<uint32_t>(plan.sources.size());
      plan.sources.push_back(call);
    }
    const auto [at, fresh] = keyAt.try_emplace(named(key), static_cast<uint32_t>(plan.keys.size()));
    if (fresh) plan.keys.push_back(key);
    if (pairs.emplace(at->second, sourceAt[call]).second) plan.gens.push_back({at->second, sourceAt[call], {}, {}});
  }

  const AmirModule& m;
  NoiseStructure& plan;
  const std::vector<ir::Inst>& insts;
  std::map<std::tuple<bool, uint32_t, uint32_t>, uint32_t> keyAt;  // in plan.keys
  std::vector<uint32_t> sourceAt;                                  // per call: in plan.sources
  std::vector<uint32_t> seen;                                      // the contribution that came by last
  std::set<std::pair<uint32_t, uint32_t>> pairs;                   // (key, source)
  std::vector<std::vector<uint32_t>> storesOf;                     // per variable
};

std::string escaped(std::string_view t) {
  std::string r;
  for (unsigned char ch : t) {
    if (std::isalnum(ch) || ch == '_') {
      r += static_cast<char>(ch);
    } else {
      char buf[4];
      std::snprintf(buf, sizeof buf, "Z%02x", ch);
      r += buf;
    }
  }
  return r;
}

// The names of a generator's row and column.
void nameGenerators(const AmirModule& m, const StringInterner& strings, NoiseStructure& plan) {
  auto netName = [&](uint32_t net) {
    return net == kNone32 ? std::string("gnd") : std::string(strings.str(m.nets[net]));
  };
  for (NoiseStructure::Gen& g : plan.gens) {
    const Key& key = plan.keys[g.key];
    if (key.flow) {
      g.row = escaped(netName(key.pos));
      g.col = escaped(netName(key.neg));
    } else {
      const std::string neg = key.neg == kNone32 ? "" : "," + netName(key.neg);
      g.row = g.col = escaped("flow(" + netName(key.pos) + neg + ")");
    }
  }
}

}  // namespace

NoiseStructure noiseStructure(const AmirModule& m, const StringInterner& strings) {
  NoiseStructure plan;
  plan.keyOf.assign(m.body.insts.size(), kNone32);
  NoiseWalk(m, plan).run();
  nameGenerators(m, strings, plan);
  return plan;
}

}  // namespace vams
