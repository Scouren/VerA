// The digital VPI host (digital_vpi.h). Attributes (IEEE 1364-2005 3.8, 26.6.42).
#include "digital_vpi.h"

namespace vams::dig {

void Sim::VpiHost::buildAttrs() {
  attrsBuilt = true;
  auto specsOf = [&](uint32_t attrs, std::vector<uint32_t>& specs) {
    for (uint32_t sp : s.ast.list(NodeId(attrs)))
      if (s.kind(sp) == NodeKind::AttrSpec) specs.push_back(sp);
  };
  std::vector<std::pair<uint32_t, std::vector<uint32_t>>> found;
  for (uint32_t n = 1; n < s.ast.size(); ++n) {
    if (s.kind(n) != NodeKind::Attributed) continue;
    std::vector<uint32_t> specs;
    uint32_t t = n;
    while (s.kind(t) == NodeKind::Attributed) {  // (* a *) (* b *) item: a's, then b's
      specsOf(s.ast.lhs(NodeId(t)), specs);
      t = s.ast.rhs(NodeId(t));
    }
    found.emplace_back(t, std::move(specs));
  }
  for (auto [node, attrs] : s.ast.sideAttributes) {  // those the tree has no place for (parser)
    std::vector<uint32_t> specs;
    specsOf(attrs, specs);
    found.emplace_back(node, std::move(specs));
  }
  for (auto& [t, specs] : found) {
    std::vector<uint32_t>& own = attrsOwn[t];
    if (specs.size() > own.size()) own = specs;  // the outermost wrapper holds them all
    // A declaration or assignment list: the attributes are each member's (3.8).
    NodeKind k = s.kind(t);
    if (k == NodeKind::WireDecl || k == NodeKind::VarDecl || k == NodeKind::EventDecl || k == NodeKind::AssignGroup ||
        k == NodeKind::PortDecl || k == NodeKind::Instance || k == NodeKind::InstanceBodies || k == NodeKind::GateInst)
      s.ast.forEachChild(NodeId(t), [&](NodeId c) {
        std::vector<uint32_t>& sh = attrsShared[s.unwrap(c.v)];
        if (specs.size() > sh.size()) sh = specs;
        if (s.kind(c.v) == NodeKind::InstanceBodies)
          s.ast.forEachChild(c, [&](NodeId g) { attrsShared[s.unwrap(g.v)] = specs; });
      });
  }
}

const std::vector<uint32_t>* Sim::VpiHost::attrsAt(uint32_t node) {
  if (!attrsBuilt) buildAttrs();
  if (!node) return nullptr;
  if (auto it = attrsOwn.find(node); it != attrsOwn.end()) return &it->second;
  if (auto it = attrsShared.find(node); it != attrsShared.end()) return &it->second;
  return nullptr;
}

std::vector<Sim::VpiHost::AttrSite> Sim::VpiHost::attrSites(Obj* o) {
  std::vector<AttrSite> r;
  auto parentOf = [&](uint32_t sc) {
    uint32_t p = s.scopes[sc].parent;
    return p == kNone32 ? sc : p;
  };
  if (isStmt(o)) {
    r.push_back({s.unwrap(static_cast<uint32_t>(o->a)), static_cast<uint32_t>(o->b), false});
  } else if (isExprHandle(o) && o->type != vpiSysFuncCall) {
    r.push_back({s.exprs[o->a].node, static_cast<uint32_t>(o->b), false});
  } else if (isScopeType(o->type)) {
    uint32_t sc = static_cast<uint32_t>(o->a);
    const Scope& scope = s.scopes[sc];
    if (o->type == vpiModule) {
      r.push_back({scope.defNode, sc, true});
      if (scope.instanceOf) r.push_back({scope.instanceOf, parentOf(sc), false});
      if (scope.instNode) r.push_back({scope.instNode, parentOf(sc), false});
    } else {
      r.push_back({scope.defNode, parentOf(sc), false});
    }
  } else if (isWholeObj(o)) {
    const Object& ob = s.objects[o->a];
    r.push_back({ob.node, ob.scope, false});
  } else {
    switch (o->type) {
      case vpiPort: {
        uint32_t sc = static_cast<uint32_t>(o->a);
        const PortInfo& p = s.modulePorts[sc][o->b];
        r.push_back({p.node, sc, false});
        // The connection of the instance: `.name(...)` of the port, or the one in its position.
        if (uint32_t inst = s.scopes[sc].instNode) {
          uint32_t k = 0;
          for (uint32_t c : s.ast.list(NodeId(inst))) {
            uint32_t u = s.unwrap(c);
            if (s.kind(u) == NodeKind::Range) continue;
            bool named = s.kind(u) == NodeKind::PortConn;
            if ((named && p.name.v && s.tokText(s.ast.mainToken(NodeId(u))) == s.symText(p.name)) ||
                (!named && k == o->b))
              r.push_back({u, s.scopes[sc].parent, false});
            ++k;
          }
        }
        break;
      }
      case vpiContAssign: r.push_back({s.assigns[o->a].node, s.assigns[o->a].scope, false}); break;
      case vpiInitial:
      case vpiAlways: r.push_back({s.design.items[o->a].node, s.design.items[o->a].scope, false}); break;
      case vpiGate:
      case vpiSwitch:
      case vpiUdp: r.push_back({s.gates[o->a].node, s.gates[o->a].scope, false}); break;
      default: break;
    }
  }
  return r;
}

bool Sim::VpiHost::attrIterate(Obj* owner, std::vector<Obj*>& out) {
  if (owner->type == vpiAttribute)
    return fail("VPI-REL", "vpi_iterate: an attribute has no relationship 105 (vpiAttribute)");
  std::vector<std::pair<std::string, Obj*>> found;  // by name: a later one replaces an earlier one (3.8)
  for (const AttrSite& site : attrSites(owner)) {
    const std::vector<uint32_t>* specs = attrsAt(site.node);
    if (!specs) continue;
    for (uint32_t sp : *specs) {
      std::string name(s.tokText(s.ast.mainToken(NodeId(sp))));
      Obj* a = make(vpiAttribute, sp, (uint64_t(site.scope) << 1) | (site.definition ? 1 : 0),
                    reinterpret_cast<uint64_t>(owner));
      auto it = std::find_if(found.begin(), found.end(), [&](auto& f) { return f.first == name; });
      if (it != found.end())
        it->second = a;
      else
        found.emplace_back(name, a);
    }
  }
  for (auto& [name, a] : found) out.push_back(a);
  return true;
}

bool Sim::VpiHost::attrValue(Obj* o, Value& v, bool& isSigned, bool& isString) {
  uint32_t value = s.ast.lhs(NodeId(static_cast<uint32_t>(o->a)));
  isSigned = false;
  isString = false;
  if (!value) {  // 3.8: no value is 1
    v.v = LogicVec::fromInt(32, 1);
    isSigned = true;
    return true;
  }
  if (!s.constValue(static_cast<uint32_t>(o->b >> 1), value, v, true, &isSigned, &isString))
    return fail("VPI-VALUE", "vpi_get_value: the attribute's value is not a constant");
  return true;
}

}  // namespace vams::dig
