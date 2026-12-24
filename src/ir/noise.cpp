// The structure of the noise generators (noise.h).
#include "vams/ir/noise.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>
#include <optional>

namespace vams {

NoiseStructure noiseStructure(const AmirModule& m, const StringInterner& strings) {
  NoiseStructure plan;
  const auto& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  plan.keyOf.assign(n, kNone32);
  auto isNoise = [&](uint32_t i) {
    if (static_cast<AOp>(insts[i].op) != AOp::CallN) return false;
    Builtin b = static_cast<Builtin>(insts[i].a);
    return b == Builtin::WhiteNoise || b == Builtin::FlickerNoise || b == Builtin::NoiseTable || b == Builtin::NoiseTableLog;
  };
  auto keyOf = [&](const ir::Inst& in) -> std::optional<NoiseStructure::Key> {
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow: return NoiseStructure::Key{true, in.a, in.b};
      case AOp::ContribPotential: return NoiseStructure::Key{false, in.a, in.b};
      case AOp::ContribKeyed: return NoiseStructure::Key{in.b != 0, m.keyed[in.a].pos, m.keyed[in.a].neg};
      default: return std::nullopt;
    }
  };
  struct Pair {
    NoiseStructure::Key key;
    uint32_t site;
  };
  std::vector<Pair> pairs;
  std::vector<std::vector<uint32_t>> storesOf(m.memory.size());
  for (uint32_t i = 0; i < n; ++i)
    if (static_cast<AOp>(insts[i].op) == AOp::Store && insts[i].a < storesOf.size()) storesOf[insts[i].a].push_back(i);
  std::vector<uint8_t> seen(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    std::optional<NoiseStructure::Key> key = keyOf(insts[i]);
    if (!key) continue;
    std::fill(seen.begin(), seen.end(), 0);
    std::function<void(uint32_t)> walk = [&](uint32_t v) {
      if (v == kNone32 || v >= n || seen[v]) return;
      seen[v] = 1;
      if (isNoise(v)) {
        if (!std::ranges::contains(plan.sources, v)) plan.sources.push_back(v);
        if (!std::ranges::any_of(pairs, [&](const Pair& p) { return p.key == *key && p.site == v; })) pairs.push_back(Pair{*key, v});
        return;
      }
      const ir::Inst& in = insts[v];
      const ir::OpInfo& oi = kAmirOps[in.op];
      if (static_cast<AOp>(in.op) == AOp::Load) {
        for (uint32_t st : storesOf[in.a]) walk(insts[st].c);
        return;
      }
      if (static_cast<AOp>(in.op) == AOp::Arg) {
        walk(in.a);
        walk(in.b);
        return;
      }
      if (oi.a == ir::Operand::V) walk(in.a);
      if (oi.b == ir::Operand::V || oi.b == ir::Operand::O) walk(in.b);
      if (oi.c == ir::Operand::V) walk(in.c);
    };
    walk(insts[i].c);
  }
  if (plan.sources.empty()) return plan;
  auto escape = [](std::string_view t) {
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
  };
  auto netName = [&](uint32_t net) { return net == kNone32 ? std::string("gnd") : std::string(strings.str(m.nets[net])); };
  for (const Pair& pr : pairs) {
    auto it = std::ranges::find(plan.keys, pr.key);
    uint32_t k = static_cast<uint32_t>(it - plan.keys.begin());
    if (it == plan.keys.end()) plan.keys.push_back(pr.key);
    NoiseStructure::Gen g;
    g.key = k;
    g.source = static_cast<uint32_t>(std::ranges::find(plan.sources, pr.site) - plan.sources.begin());
    if (pr.key.flow) {
      g.row = escape(netName(pr.key.pos));
      g.col = escape(netName(pr.key.neg));
    } else {
      g.row = g.col = escape("flow(" + netName(pr.key.pos) + (pr.key.neg == kNone32 ? std::string() : "," + netName(pr.key.neg)) + ")");
    }
    plan.gens.push_back(std::move(g));
  }
  for (uint32_t i = 0; i < n; ++i)
    if (std::optional<NoiseStructure::Key> key = keyOf(insts[i]))
      if (auto it = std::ranges::find(plan.keys, *key); it != plan.keys.end()) plan.keyOf[i] = static_cast<uint32_t>(it - plan.keys.begin());
  return plan;
}

}  // namespace vams
