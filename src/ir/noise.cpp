// The structure of the noise generators (noise.h).
#include "vams/ir/noise.h"

#include <cctype>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace vams {

NoiseStructure noiseStructure(const AmirModule& m, const StringInterner& strings) {
  NoiseStructure plan;
  const auto& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  plan.keyOf.assign(n, kNone32);
  auto isNoise = [&](uint32_t i) {
    if (static_cast<AOp>(insts[i].op) != AOp::CallN) return false;
    Builtin b = static_cast<Builtin>(insts[i].a);
    return b == Builtin::WhiteNoise || b == Builtin::FlickerNoise || b == Builtin::NoiseTable ||
           b == Builtin::NoiseTableLog;
  };
  auto keyOf = [&](const ir::Inst& in) -> std::optional<NoiseStructure::Key> {
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow: return NoiseStructure::Key{true, in.a, in.b};
      case AOp::ContribPotential: return NoiseStructure::Key{false, in.a, in.b};
      case AOp::ContribKeyed: return NoiseStructure::Key{in.b != 0, m.keyed[in.a].pos, m.keyed[in.a].neg};
      default: return std::nullopt;
    }
  };
  std::map<std::tuple<bool, uint32_t, uint32_t>, uint32_t> keyAt;  // in plan.keys
  auto named = [](const NoiseStructure::Key& k) {
    return std::tuple(k.flow, k.pos, k.neg);
  };
  std::vector<uint32_t> sourceAt(n, kNone32);     // in plan.sources
  std::set<std::pair<uint32_t, uint32_t>> pairs;  // (key, source)
  std::vector<std::vector<uint32_t>> storesOf(m.memory.size());
  for (uint32_t i = 0; i < n; ++i)
    if (static_cast<AOp>(insts[i].op) == AOp::Store && insts[i].a < storesOf.size()) storesOf[insts[i].a].push_back(i);
  std::vector<uint32_t> seen(n, kNone32);  // the contribution that came by last
  for (uint32_t i = 0; i < n; ++i) {
    std::optional<NoiseStructure::Key> key = keyOf(insts[i]);
    if (!key) continue;
    std::function<void(uint32_t)> walk = [&](uint32_t v) {
      if (v == kNone32 || v >= n || seen[v] == i) return;
      seen[v] = i;
      if (isNoise(v)) {
        if (sourceAt[v] == kNone32) sourceAt[v] = static_cast<uint32_t>(plan.sources.size()), plan.sources.push_back(v);
        const auto [at, fresh] = keyAt.try_emplace(named(*key), static_cast<uint32_t>(plan.keys.size()));
        if (fresh) plan.keys.push_back(*key);
        if (pairs.emplace(at->second, sourceAt[v]).second) plan.gens.push_back({at->second, sourceAt[v], {}, {}});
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
  auto netName = [&](uint32_t net) {
    return net == kNone32 ? std::string("gnd") : std::string(strings.str(m.nets[net]));
  };
  for (NoiseStructure::Gen& g : plan.gens) {
    const NoiseStructure::Key& key = plan.keys[g.key];
    if (key.flow) {
      g.row = escape(netName(key.pos));
      g.col = escape(netName(key.neg));
    } else {
      g.row = g.col =
          escape("flow(" + netName(key.pos) + (key.neg == kNone32 ? std::string() : "," + netName(key.neg)) + ")");
    }
  }
  for (uint32_t i = 0; i < n; ++i)
    if (std::optional<NoiseStructure::Key> key = keyOf(insts[i]))
      if (auto it = keyAt.find(named(*key)); it != keyAt.end()) plan.keyOf[i] = it->second;
  return plan;
}

}  // namespace vams
