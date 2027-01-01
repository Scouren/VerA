// The digital VPI host (digital_vpi.h). One-to-one relationships: vpi_handle (IEEE 1364-2005 27.11).
#include "digital_vpi.h"

namespace vams::dig {

Obj* Sim::VpiHost::exprHandle(uint32_t e, uint32_t scope) {
  const Expr& x = s.exprs[e];
  switch (x.op) {
    case EOp::Read: return objHandle(x.a);
    case EOp::ReadElem: {
      uint32_t elem = 0;
      const Object& o = s.objects[x.a];
      if (s.extra[x.b] == o.dims.size()) {
        std::vector<int64_t> idx;
        bool ok = true;
        for (uint32_t i = 0; i < s.extra[x.b]; ++i) {
          const Expr& ix = s.exprs[s.extra[x.b + 1 + i]];
          if (ix.op != EOp::Const)
            ok = false;
          else {
            int64_t v = 0;
            ok = ok && lv::toInt64(s.consts[ix.a], ix.isSigned(), v);
            idx.push_back(v);
          }
        }
        if (ok && elemOf(x.a, idx, elem)) return elemHandle(x.a, elem);
      }
      return make(vpiVarSelect == elemType(x.a) ? vpiVarSelect : vpiMemoryWord, e, scope, kExpr);
    }
    case EOp::Const:
    case EOp::RealConst: return make(vpiConstant, e, scope, kExpr);
    case EOp::PartSel: return make(vpiPartSelect, e, scope, kExpr);
    case EOp::IdxPartSel: return make(vpiIndexedPartSelect, e, scope, kExpr);
    case EOp::BitSel: return make(vpiBitSelect, e, scope, kExpr);
    case EOp::Call: return make(vpiFuncCall, e, scope, kExpr);
    case EOp::SysCall:
      if (auto it = exprSite.find(e); it != exprSite.end()) return make(vpiSysFuncCall, it->second);
      return make(vpiSysFuncCall, e, scope, kBuiltinCall);  // a built-in system function
    case EOp::Scope: return scopeHandle(x.a);
    case EOp::Resize:
      if (s.exprs[x.a].width && x.node == s.exprs[x.a].node) return exprHandle(x.a, scope);
      return make(vpiOperation, e, scope, kExpr);
    default: return make(vpiOperation, e, scope, kExpr);
  }
}

// An expression handle: a = expression, b = scope (never the root, 0), c = 1. Element 0 of
// an integer, time or real array is (vpiVarSelect, declaration, 0, 1): told apart by b = 0.
bool Sim::VpiHost::isExprHandle(const Obj* o) const {
  return (o->c == kExpr && (o->type == vpiConstant || o->type == vpiOperation || o->type == vpiPartSelect ||
                            o->type == vpiIndexedPartSelect || o->type == vpiBitSelect || o->type == vpiFuncCall ||
                            ((o->type == vpiVarSelect || o->type == vpiMemoryWord) && o->b != 0))) ||
         (o->type == vpiSysFuncCall && o->c == kBuiltinCall);
}

Obj* Sim::VpiHost::nodeExpr(uint32_t scope, uint32_t node) {
  if (!node) return nullptr;
  node = s.unwrap(node);
  uint64_t key = (uint64_t(scope) << 32) | node;
  auto it = boundExpr.find(key);
  if (it == boundExpr.end()) {
    s.quiet++;
    uint32_t e = s.bindSelf(scope, node, false);
    if (const elab::Expr& x = s.exprs[e]; !x.isReal() && x.op != EOp::Empty && x.op != EOp::Scope)
      e = s.finish(e);  // it has no context: the operands at its own size (IEEE 1364-2005 5.4)
    s.quiet--;
    it = boundExpr.emplace(key, e).first;
  }
  return exprHandle(it->second, scope);
}

// What is reached without an object: the call being executed, the last $timeformat.
Obj* Sim::VpiHost::relationFromNull(int32_t type) {
  if (type == vpiSysTfCall) {
    if (callStack.empty()) return nullptr;
    uint32_t site = callStack.back();
    return make(sites[site].expr == kNone32 ? vpiSysTaskCall : vpiSysFuncCall, site);
  }
  if (type == vpiActiveTimeFormat) {
    if (s.activeTimeformat.first == kNone32) return nullptr;
    return stmtHandle(s.activeTimeformat.second, s.activeTimeformat.first);
  }
  return failObj("VPI-ARG", "vpi_handle: no relationship of type " + std::to_string(type) + " from NULL");
}

// From the delay, event or repeat control inside an assignment.
Obj* Sim::VpiHost::timingRelation(int32_t type, Obj* ref) {
  uint32_t n = static_cast<uint32_t>(ref->a), sc = static_cast<uint32_t>(ref->b);
  if (type == vpiDelay && ref->type == vpiDelayControl) {
    std::span<const uint32_t> d = s.ast.list(NodeId(n));
    return d.empty() ? nullptr : nodeExpr(sc, d[0]);
  }
  if (type == vpiCondition && ref->type == vpiEventControl) return eventCondition(n, sc);
  if (type == vpiStmt && ref->type != vpiRepeatControl)
    return nullptr;  // an intra-assignment delay or event control controls no statement of its own
  if (ref->type == vpiRepeatControl) {
    if (type == vpiExpr) return nodeExpr(sc, s.ast.lhs(NodeId(n)));
    if (type == vpiEventControl) return make(vpiEventControl, s.ast.rhs(NodeId(n)), sc, kAssignTiming);
  }
  return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " here");
}

// From a net, a variable, a named event, their elements and bits, and from a word that an expression selects.
Obj* Sim::VpiHost::objectRelation(int32_t type, Obj* ref) {
  if (isExprHandle(ref)) {  // a vpiVarSelect or vpiMemoryWord of an expression
    if (type == vpiParent) return objHandle(s.exprs[ref->a].a);
    if (type == vpiIndex)
      return exprHandle(s.extra[s.exprs[ref->a].b + s.extra[s.exprs[ref->a].b]],
                        static_cast<uint32_t>(ref->b));  // the rightmost index
    if (type == vpiModule) return scopeHandle(moduleOf(static_cast<uint32_t>(ref->b)));
    return failObj("VPI-REL", "vpi_handle: no such relationship from a select");
  }
  uint32_t id = static_cast<uint32_t>(ref->a);
  const Object& o = s.objects[id];
  switch (type) {
    case vpiModule: return scopeHandle(moduleOf(o.scope));
    case vpiScope: return scopeHandle(o.scope);
    case vpiParent:
      if (ref->c && ref->b == 0) return objHandle(id);
      if (ref->b) return ref->c ? elemHandle(id, static_cast<uint32_t>(ref->c - 1)) : objHandle(id);
      return failObj("VPI-REL", "vpi_handle: a whole net or variable has no parent (only a select has one)");
    case vpiSimNet:  // 26.6.6 o: the one net of those that are joined (12.3.10)
      if (o.kind != ObjKind::Net) break;
      return ref->b   ? make(vpiNetBit, s.rep(id), ref->b, ref->c)
             : ref->c ? elemHandle(s.rep(id), static_cast<uint32_t>(ref->c - 1))
                      : objHandle(s.rep(id));
    case vpiDelay:
      if (o.kind != ObjKind::Net) break;
      return s.netDelays.count(id) ? delayHandle(4, id) : nullptr;
    case vpiExpr:  // 26.6.7 k: the value a declaration assigns
      if (o.kind == ObjKind::Net || o.kind == ObjKind::Event) break;
      for (uint32_t i : s.scopes[o.scope].items)
        if (const elab::Item& it = s.design.items[i]; it.kind == elab::Item::VarInit && it.aux == id)
          return nodeExpr(o.scope, s.ast.list(NodeId(it.node)).back());
      return nullptr;
    case vpiIndex: {
      if (ref->c == 0 && ref->b == 0) return nullptr;
      int64_t idx;
      if (ref->b) {
        int64_t off = static_cast<int64_t>(ref->b) - 1;
        idx = o.range.left >= o.range.right ? o.range.right + off : o.range.right - off;
      } else {
        std::string suf = elemSuffix(id, static_cast<uint32_t>(ref->c - 1));
        idx = std::strtoll(suf.c_str() + suf.rfind('[') + 1, nullptr, 10);
      }
      return constHandle(LogicVec::fromInt(32, idx), true);
    }
    case vpiLeftRange:
    case vpiRightRange: {
      if (ref->b) return nullptr;
      if (isArray(ref)) {
        const Dim& d = o.dims.back();  // 26.6.8 f: the rightmost range
        return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? d.left : d.right), true);
      }
      if (o.kind == ObjKind::Real || o.kind == ObjKind::Event)
        return failObj("VPI-REL", "vpi_handle: a real or an event has no range");
      if (o.kind == ObjKind::Var && o.var != VarType::Reg) return nullptr;  // 26.6.8 f: only an array of variables
      return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? o.range.left : o.range.right), true);
    }
    default: break;
  }
  return failObj("VPI-REL", std::string("vpi_handle: a ") +
                                (vpi::typeName(ref->type) ? vpi::typeName(ref->type) : "object") +
                                " has no relationship " + std::to_string(type));
}

// From a module, a task, a function, a named block or a generate scope.
Obj* Sim::VpiHost::scopeRelation(int32_t type, Obj* ref) {
  uint32_t sc = static_cast<uint32_t>(ref->a);
  const Scope& scope = s.scopes[sc];
  switch (type) {
    case vpiModule:
      if (ref->type == vpiModule) {
        uint32_t p = scope.parent;
        while (p != kNone32 && p != 0 && s.scopes[p].kind != ScopeKind::Module) p = s.scopes[p].parent;
        return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
      }
      return scopeHandle(moduleOf(sc));
    case vpiScope: {
      uint32_t p = scope.parent;
      return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
    }
    case vpiModuleArray:
      if (ref->type == vpiModule && scope.arrayCount) {
        for (uint32_t c : s.scopes[scope.parent].children)
          if (s.scopes[c].instanceOf == scope.instanceOf && s.scopes[c].arrayPos == 0) return make(vpiModuleArray, c);
      }
      return nullptr;
    case vpiIndex:
      if (ref->type == vpiModule && scope.arrayCount) return constHandle(LogicVec::fromInt(32, scope.arrayIndex), true);
      if (ref->type == vpiGenScope && genMember(sc)) return constHandle(LogicVec::fromInt(32, scope.genvarValue), true);
      return nullptr;
    case vpiGenScopeArray:
      if (ref->type == vpiGenScope && genMember(sc)) return make(vpiGenScopeArray, genElements(sc).front());
      return nullptr;
    case vpiStmt:
      if (ref->type == vpiTask || ref->type == vpiFunction) {
        std::span<const uint32_t> kids = s.ast.list(NodeId(scope.defNode));
        return kids.empty() ? nullptr : stmtHandle(kids.back(), sc);
      }
      break;
    case vpiLeftRange:  // 26.6.18: of a function's result
    case vpiRightRange:
      if (ref->type == vpiFunction && scope.routine != kNone32 && s.routines[scope.routine].result != kNone32) {
        const Object& r = s.objects[s.routines[scope.routine].result];
        return r.hasRange
                   ? constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? r.range.left : r.range.right), true)
                   : nullptr;
      }
      break;
    default: break;
  }
  return failObj("VPI-REL", "vpi_handle: a scope has no relationship " + std::to_string(type));
}

// From every other kind of object.
Obj* Sim::VpiHost::otherRelation(int32_t type, Obj* ref) {
  switch (ref->type) {
    case vpiModuleArray: {
      const Scope& first = s.scopes[ref->a];
      if (type == vpiModule || type == vpiScope) {
        uint32_t p = first.parent;
        return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
      }
      if (type == vpiLeftRange || type == vpiRightRange) {
        std::vector<uint32_t> el = arrayElements(static_cast<uint32_t>(ref->a));
        int64_t a = s.scopes[el.front()].arrayIndex, b = s.scopes[el.back()].arrayIndex;
        return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? a : b), true);
      }
      if (type == vpiExpr) {
        // The connections of the array: a list operation.
        return make(vpiOperation, ref->a, 0, kArrayPorts);
      }
      return failObj("VPI-REL", "vpi_handle: a module array has no relationship " + std::to_string(type));
    }
    case vpiGenScopeArray: {
      uint32_t first = static_cast<uint32_t>(ref->a), p = s.scopes[first].parent;
      if (type == vpiModule) return scopeHandle(moduleOf(p));
      if (type == vpiScope || type == vpiParent) return p == kNone32 || p == 0 ? nullptr : scopeHandle(p);
      return failObj("VPI-REL", "vpi_handle: a generate scope array has no relationship " + std::to_string(type));
    }
    case vpiRange: {  // one declared dimension of an array (b = dimension + 1)
      const Dim& d = s.objects[ref->a].dims[ref->b - 1];
      if (type == vpiLeftRange || type == vpiRightRange)
        return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? d.left : d.right), true);
      if (type == vpiParent) return objHandle(static_cast<uint32_t>(ref->a));
      return failObj("VPI-REL", "vpi_handle: a range has no relationship " + std::to_string(type));
    }
    case vpiParamAssign:
    case vpiDefParam: {
      const Param& p = s.params[ref->a];
      if (type == vpiLhs) return make(vpiParameter, ref->a);
      if (type == vpiRhs) return p.valueNode ? nodeExpr(p.valueScope, p.valueNode) : nullptr;
      if (type == vpiModule) return scopeHandle(moduleOf(ref->type == vpiDefParam ? p.valueScope : p.scope));
      return failObj("VPI-REL", "vpi_handle: a parameter assignment has no relationship " + std::to_string(type));
    }
    case vpiParameter:
    case vpiSpecParam:
      if (type == vpiModule) return scopeHandle(moduleOf(s.params[ref->a].scope));
      if (type == vpiExpr)
        return s.params[ref->a].valueNode
                   ? nodeExpr(
                         s.params[ref->a].valueScope == kNone32 ? s.params[ref->a].scope : s.params[ref->a].valueScope,
                         s.params[ref->a].valueNode)
                   : nullptr;
      if (type == vpiScope) return scopeHandle(s.params[ref->a].scope);
      if (type == vpiLeftRange || type == vpiRightRange) {
        const Param& p = s.params[ref->a];
        if (!p.hasRange) return nullptr;
        return constHandle(LogicVec::fromInt(32, type == vpiLeftRange ? p.range.left : p.range.right), true);
      }
      return failObj("VPI-REL", "vpi_handle: a parameter has no relationship " + std::to_string(type));
    case vpiPort: {
      uint32_t sc = static_cast<uint32_t>(ref->a);
      const PortInfo& p = s.modulePorts[sc][ref->b];
      if (type == vpiModule || type == vpiScope) return scopeHandle(sc);
      if (type == vpiLowConn) {
        if (p.obj != kNone32) return objHandle(p.obj);
        return p.exprNode ? nodeExpr(sc, p.exprNode) : nullptr;  // 26.6.5 g: none for a null port
      }
      if (type == vpiHighConn) {
        for (const elab::PortBinding& pb : s.scopes[sc].bindings)
          if (pb.port == ref->b && pb.actual) return nodeExpr(s.scopes[sc].parent, pb.actual);
        return nullptr;
      }
      return failObj("VPI-REL", "vpi_handle: a port has no relationship " + std::to_string(type));
    }
    case vpiPortBit: {
      const uint32_t sc = static_cast<uint32_t>(ref->a), port = static_cast<uint32_t>(ref->b),
                     bit = static_cast<uint32_t>(ref->c - 1);
      if (type == vpiParent) return make(vpiPort, sc, port);
      if (type == vpiModule || type == vpiScope) return scopeHandle(sc);
      const PortInfo& p = s.modulePorts[sc][port];
      if (type == vpiLowConn)
        return p.obj != kNone32 ? bitHandle({p.obj, 0, 0, s.objects[p.obj].width}, bit)
                                : exprBit(lowExpr(sc, port), bit);
      if (type == vpiHighConn) {  // a complex connection has no bits: the whole
        Obj* b = exprBit(highExpr(sc, port), bit);
        return b ? b : handle(vpiHighConn, make(vpiPort, sc, port));
      }
      return failObj("VPI-REL", "vpi_handle: a port bit has no relationship " + std::to_string(type));
    }
    case vpiContAssignBit: {  // 26.6.24: a = the assignment, b = bit + 1
      Obj* whole = make(vpiContAssign, ref->a);
      return type == vpiParent ? whole : handle(type, whole);
    }
    case vpiGate:
    case vpiSwitch:
    case vpiUdp:
      if (type == vpiModule || type == vpiScope) return scopeHandle(s.gates[ref->a].scope);
      if (type == vpiDelay) return delayHandle(1, static_cast<uint32_t>(ref->a));
      return failObj("VPI-REL", "vpi_handle: a primitive has no relationship " + std::to_string(type));
    case vpiPrimTerm: {
      const Gate& g = s.gates[ref->a];
      if (type == vpiPrimitive || type == vpiParent) return primHandle(static_cast<uint32_t>(ref->a));
      if (type == vpiExpr) {
        uint32_t t = static_cast<uint32_t>(ref->b - 1);
        if (t < g.outputs.size()) return lvalHandle(g.outputs[t], g.scope);
        return exprHandle(g.inputs[t - g.outputs.size()], g.scope);
      }
      return failObj("VPI-REL", "vpi_handle: a terminal has no relationship " + std::to_string(type));
    }
    case vpiContAssign: {
      const ContAssign& a = s.assigns[ref->a];
      if (type == vpiDelay) return delayHandle(2, static_cast<uint32_t>(ref->a));
      if (type == vpiModule || type == vpiScope) return scopeHandle(moduleOf(a.scope));
      if (type == vpiRhs) return exprHandle(a.expr, a.scope);
      if (type == vpiLhs) return lvalHandle(a.lval, a.scope);
      return failObj("VPI-REL", "vpi_handle: a continuous assignment has no relationship " + std::to_string(type));
    }
    case vpiInitial:
    case vpiAlways: {
      const elab::Item& it = s.design.items[ref->a];
      if (type == vpiModule || type == vpiScope) return scopeHandle(moduleOf(it.scope));
      if (type == vpiStmt) {
        if (ref->type == vpiAlways && s.ast.lhs(NodeId(it.node)))
          return make(vpiEventControl, it.node, it.scope, kAlwaysCtl);
        return stmtHandle(ref->type == vpiAlways ? s.ast.rhs(NodeId(it.node)) : s.ast.lhs(NodeId(it.node)), it.scope);
      }
      return failObj("VPI-REL", "vpi_handle: a process has no relationship " + std::to_string(type));
    }
    case vpiSysTaskCall:
    case vpiSysFuncCall: {
      if (ref->c == kBuiltinCall)
        return failObj("VPI-REL", "vpi_handle: a built-in system function call has no relationship here");
      const Site& st = sites[ref->a];
      if (type == vpiScope) return scopeHandle(st.scope);
      if (type == vpiModule) return scopeHandle(moduleOf(st.scope));
      if (type == vpiUserSystf) return V().systfs()[st.systf].handle;
      return failObj("VPI-REL",
                     "vpi_handle: a system task or function call has no relationship " + std::to_string(type));
    }
    case vpiSchedEvent:
      if (type == vpiExpr || type == vpiParent) return objHandle(static_cast<uint32_t>(ref->b >> 32));
      return failObj("VPI-REL", "vpi_handle: a scheduled event has no relationship " + std::to_string(type));
    default:
      if (isExprHandle(ref)) return exprRelation(type, ref);
      return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from this object");
  }
}

// From an expression.
Obj* Sim::VpiHost::exprRelation(int32_t type, Obj* ref) {
  const Expr& x = s.exprs[ref->a];
  if (type == vpiParent && (x.op == EOp::PartSel || x.op == EOp::BitSel || x.op == EOp::IdxPartSel))
    return exprHandle(x.a, static_cast<uint32_t>(ref->b));
  if (type == vpiIndex && x.op == EOp::BitSel) return exprHandle(x.b, static_cast<uint32_t>(ref->b));
  if (type == vpiBaseExpr && x.op == EOp::IdxPartSel) return exprHandle(x.b, static_cast<uint32_t>(ref->b));  // 26.6.25
  if (type == vpiWidthExpr && x.op == EOp::IdxPartSel)
    return constHandle(LogicVec::fromInt(32, static_cast<int32_t>(x.width)), true);
  if (type == vpiModule)
    return scopeHandle(moduleOf(static_cast<uint32_t>(ref->b)));  // (no vpiScope: Verilog-AMS 11.6.19)
  if ((type == vpiLeftRange || type == vpiRightRange) && x.op == EOp::PartSel && x.node &&
      s.kind(s.unwrap(x.node)) == NodeKind::RangeSelect)  // 26.6.26: as written
    return nodeExpr(static_cast<uint32_t>(ref->b),
                    s.ast.extra[s.ast.rhs(NodeId(s.unwrap(x.node))) + (type == vpiRightRange)]);
  if (type == vpiLeftRange && x.op == EOp::PartSel)
    return constHandle(LogicVec::fromInt(32, static_cast<int32_t>(x.b) + x.width - 1), true);
  if (type == vpiRightRange && x.op == EOp::PartSel)
    return constHandle(LogicVec::fromInt(32, static_cast<int32_t>(x.b)), true);
  return failObj("VPI-REL", "vpi_handle: an expression has no relationship " + std::to_string(type));
}

Obj* Sim::VpiHost::handle(int32_t type, Obj* ref) {
  if (ref && ref->frame) {
    if (type == vpiFrame) return ref->frame;
    return ofFrame(ref->frame, handle(type, ref->ref));
  }
  if (ref && ref->type == vpiFrame) return frameRelation(type, ref);
  if (type == vpiFrame && !ref) {
    const std::shared_ptr<dig::Frame> active = activeFrame();
    return active ? frameHandle(active) : nullptr;
  }
  if (Obj* r = nullptr; ref && passHandleOf(type, ref, r)) return r;
  if (ref && ref->type == vpiAttribute) {
    if (type == vpiParent) return reinterpret_cast<Obj*>(ref->c);
    return failObj("VPI-REL", "vpi_handle: an attribute has no relationship " + std::to_string(type));
  }
  if (Obj* r = nullptr; ref && udpHandle(type, ref, r)) return r;
  if (Obj* r = nullptr; ref && evSelHandle(type, ref, r)) return r;
  if (Obj* r = nullptr; ref && specifyHandle(type, ref, r)) return r;
  if (ref &&
      ((ref->type == vpiSysTaskCall && isStmt(ref)) || (ref->type == vpiSysFuncCall && ref->c == kBuiltinCall)) &&
      type == vpiUserSystf)  // a built-in one was not registered
    return nullptr;
  if (ref && ref->type == vpiFuncCall && isExprHandle(ref) &&
      type == vpiFunction)  // 26.6.18: the function a call calls
    return scopeHandle(s.routines[s.exprs[ref->a].a].scope);
  if (!ref) return relationFromNull(type);
  if (isStmt(ref)) {
    if (ref->type == vpiCaseItem) {
      if (type == vpiStmt) {
        uint32_t n = static_cast<uint32_t>(ref->a);
        uint32_t st = s.kind(n) == NodeKind::CaseDefault ? s.ast.lhs(NodeId(n)) : s.ast.list(NodeId(n)).back();
        return stmtHandle(st, static_cast<uint32_t>(ref->b));
      }
      return failObj("VPI-REL", "vpi_handle: a case item has no relationship " + std::to_string(type));
    }
    return stmtRelation(type, ref);
  }
  if (ref->c == kAssignTiming && isSyntax(ref)) return timingRelation(type, ref);
  if (ref->type == vpiOperation && (ref->c == kEdge || ref->c == kEventOr)) {
    if (type == vpiModule || type == vpiScope)
      return scopeHandle(type == vpiModule ? moduleOf(static_cast<uint32_t>(ref->b)) : static_cast<uint32_t>(ref->b));
    return failObj("VPI-REL", "vpi_handle: an event expression has no relationship " + std::to_string(type));
  }
  if (isObjType(ref->type)) return objectRelation(type, ref);
  if (isScopeType(ref->type)) return scopeRelation(type, ref);
  return otherRelation(type, ref);
}

Obj* Sim::VpiHost::constHandle(const LogicVec& v, bool isSigned) {
  uint32_t e = s.addConst(v, isSigned, 0);
  return make(vpiConstant, e, 0, kExpr);
}

// What an assignment or an output terminal drives.
Obj* Sim::VpiHost::lvalHandle(uint32_t l, uint32_t scope) {
  const LVal& lv = s.lvals[l];
  if (lv.op == LOp::Concat) return make(vpiOperation, l, scope, kTargetConcat);
  if (lv.obj == kNone32) return nullptr;
  if (lv.op == LOp::Whole) return objHandle(lv.obj);
  std::vector<Part> at;
  lvalParts(l, at);
  if (at.empty()) return nullptr;
  if (lv.op == LOp::Elem) return elemHandle(lv.obj, at[0].elem);
  if (lv.width == 1) return bitHandle(at[0], 0);
  return s.kind(lv.node) == NodeKind::RangeSelect ? nodeExpr(scope, lv.node) : objHandle(lv.obj);
}

}  // namespace vams::dig
