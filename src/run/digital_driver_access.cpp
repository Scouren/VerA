// The binder's part of the driver access functions (Verilog-AMS 9.22): which scopes are
// connect module instances, and `@(driver_update s)` as a wait on a counter variable that the
// kernel advances whenever a driver of s gets a new value (src/dig/driver_access.cpp).
#include "digital_sim.h"

namespace vams::dig {

void Sim::markConnectModules() {
  connectScope.assign(scopes.size(), 0);
  for (uint32_t s = 0; s < scopes.size(); ++s) connectScope[s] = inConnectModule(s) ? 1 : 0;
  segregateReceivers();
  // A receiver that now reads the connect module's port keeps its port connection.
  std::erase_if(inputCandidates,
                [&](const PortCandidate& pc) { return std::ranges::contains(segregatedAssigns, pc.assign); });
  bindDriverAccess();  // here too: a compiled program writes the variables it watches through the kernel
}

uint32_t Sim::driverUpdateItem(uint32_t scope, uint32_t item) {
  uint32_t sig = unwrap(ast.lhs(NodeId(item)));
  if (!inConnectModule(scope)) {
    err(DiagId::DigNotAllowed, item)
        .arg("`driver_update`")
        .arg(
            "outside a connect module: the driver access functions and `driver_update` belong to connect modules (LRM "
            "9.22)");
    return kNone32;
  }
  uint32_t obj = kNone32;
  if (sig && kind(sig) == NodeKind::Ident) {
    elab::Entity ent = lookup(scope, tokSym(ast.mainToken(NodeId(sig))));
    if (ent.kind == elab::Entity::Object) obj = ent.id;
  }
  if (obj == kNone32 || objects[obj].kind != ObjKind::Net || objects[obj].count > 1) {
    err(DiagId::DigNotAllowed, sig ? sig : item)
        .arg("this operand of `driver_update`")
        .arg("here: it names a signal, a net of the connect module (LRM 9.22.5)");
    return kNone32;
  }
  uint32_t m = scope;
  while (scopes[m].kind != ScopeKind::Module && scopes[m].parent != kNone32) m = scopes[m].parent;
  elab::Decl c;
  c.name = objects[obj].name;
  c.scope = m;
  c.kind = ObjKind::Var;
  c.var = VarType::Integer;
  c.isSigned = true;
  c.range = elab::Dim{31, 0};
  c.width = 32;
  c.node = item;
  c.declTok = objects[obj].declTok;
  uint32_t id = static_cast<uint32_t>(objects.size());
  objects.push_back(c);
  driverUpdates.emplace_back(obj, id);
  return id;
}

}  // namespace vams::dig
