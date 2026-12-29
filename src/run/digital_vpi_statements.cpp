// The digital VPI host (digital_vpi.h). Statements, event controls and event references on the syntax tree (IEEE 1364-2005 26.6.27 to 26.6.38), and the uses of an object.
#include "digital_vpi.h"

namespace vams::dig {

uint32_t Sim::VpiHost::blockScope(uint32_t node, uint32_t inScope) const {
  uint32_t mod = moduleOf(inScope);
  for (uint32_t sc = 0; sc < s.scopes.size(); ++sc)
    if (s.scopes[sc].defNode == node &&
        (s.scopes[sc].kind == ScopeKind::Block || s.scopes[sc].kind == ScopeKind::Fork) && moduleOf(sc) == mod)
      return sc;
  return kNone32;
}

Obj* Sim::VpiHost::stmtHandle(uint32_t node, uint32_t scope) {
  if (!node) return nullptr;
  node = s.unwrap(node);
  int32_t t = vpiNullStmt;
  switch (s.kind(node)) {
    case NodeKind::Block:
    case NodeKind::ParBlock: {
      bool par = s.kind(node) == NodeKind::ParBlock;
      std::span<const uint32_t> kids = s.ast.list(NodeId(node));
      if (!kids.empty() && s.kind(kids[0]) == NodeKind::Label) {
        if (uint32_t sc = blockScope(node, scope); sc != kNone32) return scopeHandle(sc);
      }
      if (!par && kids.empty() && s.tokText(s.ast.mainToken(NodeId(node))) == ";")
        t = vpiNullStmt;
      else
        t = par ? vpiFork : vpiBegin;
      break;
    }
    case NodeKind::Assign:
    case NodeKind::NonBlockingAssign: t = vpiAssignment; break;
    case NodeKind::If: t = vpiIf; break;
    case NodeKind::IfElse: t = vpiIfElse; break;
    case NodeKind::Case: t = vpiCase; break;
    case NodeKind::For: t = vpiFor; break;
    case NodeKind::While: t = vpiWhile; break;
    case NodeKind::Repeat: t = vpiRepeat; break;
    case NodeKind::Forever: t = vpiForever; break;
    case NodeKind::DelayStmt: t = vpiDelayControl; break;
    case NodeKind::EventStmt: t = vpiEventControl; break;
    case NodeKind::Wait: t = vpiWait; break;
    case NodeKind::EventTrigger: t = vpiEventStmt; break;
    case NodeKind::Disable: t = vpiDisable; break;
    case NodeKind::ProcAssign: t = vpiAssignStmt; break;
    case NodeKind::Deassign: t = vpiDeassign; break;
    case NodeKind::Force: t = vpiForce; break;
    case NodeKind::Release: t = vpiRelease; break;
    case NodeKind::TaskEnable: {
      uint32_t call = s.ast.lhs(NodeId(node));
      if (s.tokKind(s.ast.mainToken(NodeId(call))) == TK::SystemIdentifier) {
        if (auto it = siteOf.find((uint64_t(scope) << 32) | call); it != siteOf.end())
          return make(vpiSysTaskCall, it->second);
        t = vpiSysTaskCall;
      } else {
        t = vpiTaskCall;
      }
      break;
    }
    default: t = vpiNullStmt; break;
  }
  return make(t, node, scope, kStmt);
}

// The statements of a block, a fork or a named one.
std::vector<uint32_t> Sim::VpiHost::blockStmts(uint32_t node) const {
  std::vector<uint32_t> r;
  for (uint32_t c : s.ast.list(NodeId(node))) {
    uint32_t u = s.unwrap(c);
    NodeKind k = s.kind(u);
    if (k == NodeKind::Label || k == NodeKind::WireDecl || k == NodeKind::ParamGroup || k == NodeKind::EventDecl ||
        k == NodeKind::PortDecl)
      continue;
    std::string_view dn = info(k).dumpName;
    if (dn.ends_with("-decl") || dn == "signal" || dn == "params" || dn == "var") continue;
    r.push_back(u);
  }
  return r;
}

// 26.6.25 vpiUse: the statements and expressions of the object's module that name it
// directly (a name that is a statement's own operand is a use by the statement), and
// the right-hand sides of continuous assignments that name it.
bool Sim::VpiHost::isStmtKind(NodeKind k) {
  switch (k) {
    case NodeKind::Assign:
    case NodeKind::NonBlockingAssign:
    case NodeKind::If:
    case NodeKind::IfElse:
    case NodeKind::Case:
    case NodeKind::For:
    case NodeKind::While:
    case NodeKind::Repeat:
    case NodeKind::Forever:
    case NodeKind::DelayStmt:
    case NodeKind::EventStmt:
    case NodeKind::Wait:
    case NodeKind::EventTrigger:
    case NodeKind::ProcAssign:
    case NodeKind::Force:
    case NodeKind::Release:
    case NodeKind::Deassign:
    case NodeKind::TaskEnable: return true;
    default: return false;
  }
}

void Sim::VpiHost::usesOf(uint32_t id, std::vector<Obj*>& out) {
  uint32_t mod = moduleOf(s.objects[id].scope);
  uint32_t key = s.rep(id);
  auto names = [&](uint32_t sc, uint32_t n) {
    if (s.kind(n) != NodeKind::Ident) return false;
    Obj* o = nameFrom(sc, std::string(s.tokText(s.ast.mainToken(NodeId(n)))));
    return o && isObject(o) && s.rep(static_cast<uint32_t>(o->a)) == key;
  };
  auto add = [&](Obj* o) {
    if (o && std::find(out.begin(), out.end(), o) == out.end()) out.push_back(o);
  };
  // Continuous assignments: their right-hand side, or an expression inside it.
  std::unordered_set<uint32_t> assignNodes;
  for (uint32_t i = 0; i < s.assigns.size(); ++i) {
    const auto& a = s.assigns[i];
    if (a.isPort || moduleOf(a.scope) != mod) continue;
    assignNodes.insert(a.node);
    uint32_t root = s.exprs[a.expr].node;
    if (!root) continue;
    auto walk = [&](auto&& self, uint32_t n) -> void {
      s.ast.forEachChild(NodeId(n), [&](NodeId c) {
        if (names(a.scope, s.unwrap(c.v)))
          add(n == root ? exprHandle(a.expr, a.scope) : nodeExpr(a.scope, n));
        else
          self(self, c.v);
      });
    };
    if (names(a.scope, s.unwrap(root))) continue;  // the whole right-hand side is the name: the object itself
    walk(walk, root);
  }
  // Procedural statements of the module's processes, tasks and functions.
  auto walk = [&](auto&& self, uint32_t n, uint32_t sc) -> void {
    uint32_t u = s.unwrap(n);
    NodeKind k = s.kind(u);
    if (k == NodeKind::Block || k == NodeKind::ParBlock) {
      uint32_t inner = blockScope(u, sc);
      if (inner != kNone32) sc = inner;
    }
    s.ast.forEachChild(NodeId(u), [&](NodeId c) {
      uint32_t cu = s.unwrap(c.v);
      if (names(sc, cu)) {
        if (isStmtKind(k))
          add(stmtHandle(u, sc));
        else if (k != NodeKind::Block && k != NodeKind::ParBlock && !isStmtKind(k) && s.kind(u) != NodeKind::Label)
          add(nodeExpr(sc, u));
      } else {
        self(self, c.v, sc);
      }
    });
  };
  for (const auto& it : s.design.items) {
    if (it.scope >= s.scopes.size() || moduleOf(it.scope) != mod) continue;
    NodeKind k = s.kind(it.node);
    if (k != NodeKind::InitialBlock && k != NodeKind::AlwaysBlock) continue;
    walk(walk, it.node, it.scope);
  }
}

// The condition of an event control: the expression, an edge operation (c = 9, on the
// EventExpr node), or an event-or operation (c = 10, on the EventControl node).
Obj* Sim::VpiHost::eventCondition(uint32_t ctl, uint32_t scope) {
  std::span<const uint32_t> kids = s.ast.list(NodeId(ctl));
  if (kids.empty()) return nullptr;  // @*
  if (kids.size() > 1) return make(vpiOperation, ctl, scope, kEventOr);
  return eventExpr(kids[0], scope);
}

Obj* Sim::VpiHost::eventExpr(uint32_t ev, uint32_t scope) {
  std::string_view kw = s.tokText(s.ast.mainToken(NodeId(ev)));
  if (kw == "posedge" || kw == "negedge") return make(vpiOperation, ev, scope, kEdge);
  return nodeExpr(scope, s.ast.lhs(NodeId(ev)));
}

// A name as a statement of `scope` resolves it (9.5, 12.6): outward through the
// enclosing scopes of its module, then as a full hierarchical name.
Obj* Sim::VpiHost::nameFrom(uint32_t scope, const std::string& name) {
  for (uint32_t sc = scope; sc != kNone32; sc = s.scopes[sc].parent) {
    if (Obj* o = byPath(s.scopes[sc].path + "." + name)) return o;
    if (s.scopes[sc].kind == ScopeKind::Module) break;
  }
  return byPath(name);
}

Obj* Sim::VpiHost::stmtRelation(int32_t type, Obj* ref) {
  uint32_t node = static_cast<uint32_t>(ref->a), scope = static_cast<uint32_t>(ref->b);
  if (type == vpiScope) return scopeHandle(scope);
  if (type == vpiModule) return scopeHandle(moduleOf(scope));
  if (ref->c == kAlwaysCtl) {  // always @(...) stmt
    if (type == vpiStmt) return stmtHandle(s.ast.rhs(NodeId(node)), scope);
    if (type == vpiCondition) return eventCondition(s.ast.lhs(NodeId(node)), scope);
    return failObj("VPI-REL", "vpi_handle: an event control has no relationship " + std::to_string(type));
  }
  NodeKind k = s.kind(node);
  auto rhsOf = [&](uint32_t n) {
    uint32_t r = s.ast.rhs(NodeId(n));
    if (r && s.kind(r) == NodeKind::IntraAssign) r = s.ast.rhs(NodeId(r));
    return r;
  };
  switch (type) {
    case vpiStmt:
      switch (k) {
        case NodeKind::If:
        case NodeKind::DelayStmt:
        case NodeKind::EventStmt:
        case NodeKind::Wait:
        case NodeKind::While:
        case NodeKind::Repeat: return stmtHandle(s.ast.rhs(NodeId(node)), scope);
        case NodeKind::IfElse: return stmtHandle(s.ast.pairFirst(s.ast.rhs(NodeId(node))).v, scope);
        case NodeKind::Forever: return stmtHandle(s.ast.lhs(NodeId(node)), scope);
        case NodeKind::For: return stmtHandle(s.ast.list(NodeId(node)).back(), scope);
        default: break;
      }
      break;
    case vpiElseStmt:
      if (k == NodeKind::IfElse) return stmtHandle(s.ast.pairSecond(s.ast.rhs(NodeId(node))).v, scope);
      break;
    case vpiCondition:
      switch (k) {
        case NodeKind::If:
        case NodeKind::IfElse:
        case NodeKind::While:
        case NodeKind::Wait:
        case NodeKind::Repeat: return nodeExpr(scope, s.ast.lhs(NodeId(node)));
        case NodeKind::Case: return nodeExpr(scope, s.ast.list(NodeId(node))[0]);
        case NodeKind::For: return nodeExpr(scope, s.ast.list(NodeId(node))[1]);
        case NodeKind::EventStmt: return eventCondition(s.ast.lhs(NodeId(node)), scope);
        default: break;
      }
      break;
    case vpiForInitStmt:
      if (k == NodeKind::For) return stmtHandle(s.ast.list(NodeId(node))[0], scope);
      break;
    case vpiForIncStmt:
      if (k == NodeKind::For) return stmtHandle(s.ast.list(NodeId(node))[2], scope);
      break;
    case vpiLhs:
      switch (k) {
        case NodeKind::Assign:
        case NodeKind::NonBlockingAssign:
        case NodeKind::ProcAssign:
        case NodeKind::Force:
        case NodeKind::Deassign:
        case NodeKind::Release: return nodeExpr(scope, s.ast.lhs(NodeId(node)));
        default: break;
      }
      break;
    case vpiRhs:
      switch (k) {
        case NodeKind::Assign:
        case NodeKind::NonBlockingAssign:
        case NodeKind::ProcAssign:
        case NodeKind::Force: return nodeExpr(scope, rhsOf(node));
        default: break;
      }
      break;
    case vpiDelay:
      if (k == NodeKind::DelayStmt) return nodeExpr(scope, s.ast.lhs(NodeId(node)));
      break;
    case vpiDelayControl:
    case vpiEventControl:
    case vpiRepeatControl:
      if (k == NodeKind::Assign || k == NodeKind::NonBlockingAssign) {
        uint32_t r = s.ast.rhs(NodeId(node));
        if (r && s.kind(r) == NodeKind::IntraAssign) {
          uint32_t ctl = s.ast.lhs(NodeId(r));
          NodeKind ck = s.kind(ctl);
          if (type == vpiDelayControl && ck == NodeKind::Delay) return make(vpiDelayControl, ctl, scope, kAssignTiming);
          if (type == vpiEventControl && ck == NodeKind::EventControl)
            return make(vpiEventControl, ctl, scope, kAssignTiming);
          if (type == vpiRepeatControl && ck == NodeKind::RepeatEvent)
            return make(vpiRepeatControl, ctl, scope, kAssignTiming);
        }
        return nullptr;
      }
      break;
    case vpiExpr:
      if (k == NodeKind::Disable)
        return nameFrom(scope, sourceText(s.ast.lhs(NodeId(node))));  // 26.6.38: the scope it disables
      if (k == NodeKind::EventTrigger) return eventRef(scope, s.ast.lhs(NodeId(node)));
      break;
    case vpiNamedEvent:  // 26.6.27: an event statement's event, by its name from the statement's scope
      if (k == NodeKind::EventTrigger) return eventRef(scope, s.ast.lhs(NodeId(node)));
      break;
    case vpiTask:  // 26.6.37: the task a task enable calls
      if (k == NodeKind::TaskEnable) {
        uint32_t call = s.ast.lhs(NodeId(node));
        return nameFrom(scope, std::string(s.tokText(s.ast.mainToken(NodeId(call ? call : node)))));
      }
      break;
    default: break;
  }
  const char* n = vpi::typeName(ref->type);
  return failObj("VPI-REL", std::string("vpi_handle: a ") + (n ? n : "statement") + " has no relationship " +
                                std::to_string(type));
}

bool Sim::VpiHost::stmtIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  uint32_t node = static_cast<uint32_t>(ref->a), scope = static_cast<uint32_t>(ref->b);
  NodeKind k = ref->c == kStmt ? s.kind(node) : NodeKind::Block;
  if (type == vpiStmt && ref->c == kStmt && (k == NodeKind::Block || k == NodeKind::ParBlock)) {
    for (uint32_t c : blockStmts(node)) out.push_back(stmtHandle(c, scope));
    return true;
  }
  if (type == vpiCaseItem && ref->c == kStmt && k == NodeKind::Case) {
    std::span<const uint32_t> kids = s.ast.list(NodeId(node));
    for (size_t i = 1; i < kids.size(); ++i) out.push_back(make(vpiCaseItem, s.unwrap(kids[i]), scope, kStmt));
    return true;
  }
  if (type == vpiExpr && ref->type == vpiCaseItem) {  // 26.6.36: the item's expressions (none for default)
    if (s.kind(node) == NodeKind::CaseDefault) return true;
    std::span<const uint32_t> kids = s.ast.list(NodeId(node));
    for (size_t i = 0; i + 1 < kids.size(); ++i) out.push_back(nodeExpr(scope, kids[i]));
    return true;
  }
  if (type == vpiArgument && (ref->type == vpiTaskCall || ref->type == vpiSysTaskCall)) {
    uint32_t call = s.ast.lhs(NodeId(node));
    for (uint32_t a : s.ast.list(NodeId(call)))
      if (s.kind(a) != NodeKind::EmptyArg) out.push_back(nodeExpr(scope, a));
    return true;
  }
  const char* n = vpi::typeName(ref->type);
  return fail("VPI-REL",
              std::string("vpi_iterate: a ") + (n ? n : "statement") + " has no relationship " + std::to_string(type));
}

// The array and the index expressions of `arr[i]...[j]` (outermost first).
uint32_t Sim::VpiHost::eventBase(uint32_t node, std::vector<uint32_t>& idx) const {
  node = s.unwrap(node);
  while (s.kind(node) == NodeKind::Index) {
    idx.insert(idx.begin(), s.ast.rhs(NodeId(node)));
    node = s.unwrap(s.ast.lhs(NodeId(node)));
  }
  return node;
}

Obj* Sim::VpiHost::eventRef(uint32_t scope, uint32_t node) {
  std::vector<uint32_t> idx;
  uint32_t base = eventBase(node, idx);
  Obj* arr = nameFrom(scope, sourceText(base));
  if (!arr || idx.empty() || !isWholeObj(arr) || s.objects[arr->a].kind != ObjKind::Event)
    return idx.empty() ? arr : nameFrom(scope, sourceText(node));
  const Object& ob = s.objects[arr->a];
  if (idx.size() != ob.dims.size())
    return failObj("VPI-REL", "vpi_handle: `" + sourceText(node) + "` is no event of the array");
  std::vector<int64_t> at;
  bool constant = true;
  for (uint32_t n : idx) {
    Value v;
    bool sg = false;
    s.quiet++;
    bool ok = s.constValue(scope, n, v, true, &sg) && !v.isReal && !v.v.hasUnknown();
    s.quiet--;
    int64_t k = 0;
    if (!ok || !lv::toInt64(v.v, sg, k)) {
      constant = false;
      break;
    }
    at.push_back(k);
  }
  uint32_t elem = 0;
  if (constant) {
    if (!elemOf(static_cast<uint32_t>(arr->a), at, elem))
      return failObj("VPI-REL", "vpi_handle: `" + sourceText(node) + "` has no event");
    return elemHandle(static_cast<uint32_t>(arr->a), elem);
  }
  return make(vpiNamedEvent, s.unwrap(node), scope, kEvSel);
}

uint32_t Sim::VpiHost::evSelArray(Obj* o) {
  std::vector<uint32_t> idx;
  Obj* arr = nameFrom(static_cast<uint32_t>(o->b), sourceText(eventBase(static_cast<uint32_t>(o->a), idx)));
  return arr ? static_cast<uint32_t>(arr->a) : kNone32;
}

bool Sim::VpiHost::evSelHandle(int32_t type, Obj* o, Obj*& out) {
  if (!isEvSel(o)) return false;
  std::vector<uint32_t> idx;
  eventBase(static_cast<uint32_t>(o->a), idx);
  uint32_t arr = evSelArray(o), scope = static_cast<uint32_t>(o->b);
  switch (type) {
    case vpiIndex: return out = nodeExpr(scope, idx.back()), true;  // the innermost index (26.6.11)
    case vpiParent: return out = arr == kNone32 ? nullptr : objHandle(arr), true;
    case vpiScope: return out = scopeHandle(scope), true;
    case vpiModule: return out = scopeHandle(moduleOf(scope)), true;
    default:
      return out = failObj("VPI-REL", "vpi_handle: an event select has no relationship " + std::to_string(type)), true;
  }
}

bool Sim::VpiHost::evSelGet(int32_t prop, Obj* o, int32_t& out) {
  if (!isEvSel(o)) return false;
  uint32_t arr = evSelArray(o);
  switch (prop) {
    case vpiArray: return out = 1, true;
    case vpiAutomatic: return out = arr != kNone32 && s.objects[arr].isAuto, true;
    default: undefinedProp(prop, o); return out = vpiUndefined, true;
  }
}

// Puts on an event select: its element now (the index expressions are evaluated).
bool Sim::VpiHost::evSelElement(Obj* o, Obj*& elem) {
  uint32_t arr = evSelArray(o), scope = static_cast<uint32_t>(o->b);
  if (arr == kNone32) return fail("VPI-ARG", "vpi_put_value: the event array of the reference is gone");
  if (s.objects[arr].isAuto)
    return fail("VPI-ARG",
                "vpi_put_value: an event of an automatic task or function lives in an activation frame, which the VPI "
                "does not reach (IEEE 1364-2005 26.6.20)");
  std::vector<uint32_t> idx;
  eventBase(static_cast<uint32_t>(o->a), idx);
  std::vector<int64_t> at;
  for (uint32_t n : idx) {
    Obj* e = nodeExpr(scope, n);
    Value v;
    bool sg = false;
    int32_t kind = 0;
    int64_t k = 0;
    if (!e || !read(e, v, sg, kind)) return false;
    if (v.isReal || v.v.hasUnknown() || !lv::toInt64(v.v, sg, k))
      return fail("VPI-ARG", "vpi_put_value: the event select's index is unknown");
    at.push_back(k);
  }
  uint32_t el = 0;
  if (!elemOf(arr, at, el)) return fail("VPI-ARG", "vpi_put_value: the event select names no event of the array now");
  elem = elemHandle(arr, el);
  return true;
}

// Calls of tasks and functions (26.6.19) written in scope `sc` itself (not in the scopes inside it).
void Sim::VpiHost::callsIn(int32_t type, uint32_t sc, std::vector<Obj*>& out) {
  const bool task = type == vpiTaskCall || type == vpiSysTaskCall,
             sys = type == vpiSysTaskCall || type == vpiSysFuncCall;
  const Scope& scope = s.scopes[sc];
  uint32_t self = 0;
  auto walk = [&](auto&& me, uint32_t n) -> void {
    if (!n) return;
    n = s.unwrap(n);
    const NodeKind k = s.kind(n);
    if ((k == NodeKind::Block || k == NodeKind::ParBlock) && n != self && blockScope(n, sc) != kNone32)
      return;  // a named block
    if (k == NodeKind::TaskEnable) {
      const uint32_t call = s.ast.lhs(NodeId(n));
      if (task && (s.tokKind(s.ast.mainToken(NodeId(call))) == TK::SystemIdentifier) == sys)
        out.push_back(stmtHandle(n, sc));
      s.ast.forEachChild(NodeId(call), [&](NodeId c) { me(me, c.v); });
      return;
    }
    if (k == NodeKind::Call && !task && (s.tokKind(s.ast.mainToken(NodeId(n))) == TK::SystemIdentifier) == sys)
      if (Obj* e = nodeExpr(sc, n); e && e->type == type) out.push_back(e);
    s.ast.forEachChild(NodeId(n), [&](NodeId c) { me(me, c.v); });
  };
  if (scope.kind == ScopeKind::Block || scope.kind == ScopeKind::Fork) {
    self = scope.defNode;
    walk(walk, self);
  } else if (scope.kind == ScopeKind::Task || scope.kind == ScopeKind::Function) {
    std::span<const uint32_t> kids = s.ast.list(NodeId(scope.defNode));
    if (!kids.empty()) walk(walk, kids.back());
  } else {
    for (uint32_t i : scope.items) {
      const elab::Item& it = s.design.items[i];
      if (it.kind == elab::Item::Process ||
          (!task &&
           (it.kind == elab::Item::Assign || it.kind == elab::Item::NetInit || it.kind == elab::Item::VarInit)))
        walk(walk, it.node);
    }
  }
}

void Sim::VpiHost::collectSysTasks(uint32_t n, uint32_t self, std::vector<uint32_t>& out) const {
  if (!n) return;
  n = s.unwrap(n);
  NodeKind k = s.kind(n);
  if ((k == NodeKind::Block || k == NodeKind::ParBlock) && n != self) {
    std::span<const uint32_t> kids = s.ast.list(NodeId(n));
    if (!kids.empty() && s.kind(kids[0]) == NodeKind::Label) return;  // a named block: a scope of its own
  }
  if (k == NodeKind::TaskEnable) {
    if (s.tokKind(s.ast.mainToken(NodeId(s.ast.lhs(NodeId(n))))) == TK::SystemIdentifier) out.push_back(n);
    return;
  }
  switch (k) {
    case NodeKind::Block:
    case NodeKind::ParBlock:
    case NodeKind::If:
    case NodeKind::IfElse:
    case NodeKind::Case:
    case NodeKind::CaseItem:
    case NodeKind::CaseDefault:
    case NodeKind::For:
    case NodeKind::While:
    case NodeKind::Repeat:
    case NodeKind::Forever:
    case NodeKind::DelayStmt:
    case NodeKind::EventStmt:
    case NodeKind::Wait: s.ast.forEachChild(NodeId(n), [&](NodeId c) { collectSysTasks(c.v, self, out); }); return;
    default: return;
  }
}

}  // namespace vams::dig
