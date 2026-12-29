// The digital VPI host (digital_vpi.h). Which things of the design belong to a scope, and which are connected to a net:
// tables built when an application first asks, so that a walk over a design takes time in proportion to it.
#include "digital_vpi.h"

namespace vams::dig {

// `keyed`: (key, number), in the order the numbers are to be listed.
void Sim::VpiHost::Lists::build(const std::vector<std::pair<uint32_t, uint32_t>>& keyed, size_t keys) {
  first.assign(keys + 1, 0);
  for (const auto& [key, number] : keyed) ++first[key + 1];
  for (size_t k = 0; k < keys; ++k) first[k + 1] += first[k];
  std::vector<uint32_t> at(first.begin(), first.end() - 1);
  numbers.resize(keyed.size());
  for (const auto& [key, number] : keyed) numbers[at[key]++] = number;
}

// The assignments, primitives, switches and port connections by the nets and variables they name, each net standing for
// those that are one with it.
const Sim::VpiHost::Users& Sim::VpiHost::users() {
  if (users_.assignCount == s.assigns.size() && users_.gateCount == s.gates.size()) return users_;
  using Keyed = std::vector<std::pair<uint32_t, uint32_t>>;
  std::vector<uint32_t> objs;
  auto addExpr = [&](uint32_t e) {
    if (e != kNone32) s.collectReads(e, objs);
  };
  auto addTarget = [&](uint32_t l) {
    std::vector<Part> parts;
    lvalParts(l, parts);
    for (const Part& p : parts) objs.push_back(p.obj);
  };
  auto note = [&](Keyed& to, uint32_t number) {  // ... of the objects gathered, each net once
    for (uint32_t& o : objs) o = o == kNone32 ? o : s.rep(o);
    std::ranges::sort(objs);
    objs.erase(std::ranges::unique(objs).begin(), objs.end());
    for (uint32_t o : objs)
      if (o != kNone32) to.emplace_back(o, number);
    objs.clear();
  };
  Keyed assigns, gates, switches, ports;
  for (uint32_t i = 0; i < s.assigns.size(); ++i) {
    const ContAssign& a = s.assigns[i];
    if (a.isPort || a.srcObj != kNone32) continue;
    addTarget(a.lval);
    addExpr(a.expr);
    note(assigns, i);
  }
  for (uint32_t g = 0; g < s.gates.size(); ++g) {
    for (uint32_t l : s.gates[g].outputs) addTarget(l);
    for (uint32_t e : s.gates[g].inputs) addExpr(e);
    note(gates, g);
  }
  for (uint32_t w = 0; w < s.switches.size(); ++w) {
    if (s.switches[w].isPort) continue;
    objs = {s.switches[w].a.obj, s.switches[w].b.obj};
    addExpr(s.switches[w].ctl);
    note(switches, w);
  }
  users_.portOf.clear();
  for (uint32_t sc = 0; sc < s.scopes.size(); ++sc) {
    auto it = s.modulePorts.find(sc);
    if (it == s.modulePorts.end()) continue;
    for (uint32_t i = 0; i < it->second.size(); ++i) {
      const uint32_t e = highExpr(sc, i);
      if (e == kNone32) continue;
      addExpr(e);
      objs.push_back(it->second[i].obj);
      note(ports, static_cast<uint32_t>(users_.portOf.size()));
      users_.portOf.emplace_back(sc, i);
    }
  }
  users_.assigns.build(assigns, s.objects.size());
  users_.gates.build(gates, s.objects.size());
  users_.switches.build(switches, s.objects.size());
  users_.ports.build(ports, s.objects.size());
  users_.assignCount = s.assigns.size();
  users_.gateCount = s.gates.size();
  return users_;
}

// The scope of the named block `node` in the module instance that `inScope` belongs to; kNone32: it has none.
uint32_t Sim::VpiHost::blockScope(uint32_t node, uint32_t inScope) {
  for (; blocksSeen_ < s.scopes.size(); ++blocksSeen_) {
    const Scope& b = s.scopes[blocksSeen_];
    if (b.kind == ScopeKind::Block || b.kind == ScopeKind::Fork)
      blocks_.emplace(uint64_t(b.defNode) << 32 | moduleOf(blocksSeen_), blocksSeen_);
  }
  auto it = blocks_.find(uint64_t(node) << 32 | moduleOf(inScope));
  return it == blocks_.end() ? kNone32 : it->second;
}

}  // namespace vams::dig
