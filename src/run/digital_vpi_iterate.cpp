// The digital VPI host (digital_vpi.h). One-to-many relationships: vpi_iterate (IEEE 1364-2005 27.17).
#include "digital_vpi.h"

namespace vams::dig {

// What a NULL reference has: the top modules, the callbacks and times of no object, ...
bool Sim::VpiHost::iterateDesign(int32_t type, std::vector<Obj*>& out) {
  switch (type) {
    case vpiModule:
      for (uint32_t t : s.topScopes) out.push_back(scopeHandle(t));
      return true;
    case vpiUserSystf:
      for (vpi::Systf& f : V().systfs()) out.push_back(f.handle);
      return true;
    case vpiCallback:  // 26.6.39: the callbacks related to no object and no time queue
      V().eachCallback([&](vpi::Callback& cb) {
        if (vpi::isTimeReason(cb.data.reason)) return;
        if (cb.data.obj && !vpi::isActionReason(cb.data.reason)) return;
        out.push_back(cb.handle);
      });
      return true;
    case vpiTimeQueue: {  // the future times that hold events or time callbacks
      std::set<uint64_t> times;
      for (uint64_t t : s.sched.times())
        if (t > s.now) times.insert(t);
      // 26.6.40 c: the current time while events precede read-only synchronisation.
      if (started && !inReadOnly && (s.sched.holds(s.now) || readWrite.count(s.now))) times.insert(s.now);
      for (auto* m : {&atStart, &readWrite, &nbaSynch, &atEnd, &readOnly})
        for (auto& [t, id] : *m)
          if (t > s.now && !V().callback(id)->removed) times.insert(t);
      for (uint64_t t : times) out.push_back(make(vpiTimeQueue, t));
      return true;
    }
    default: return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from NULL");
  }
}

// 26.6.39: an object's callbacks, or a time queue's.
bool Sim::VpiHost::callbacksOf(Obj* ref, std::vector<Obj*>& out) {
  if (ref->type == vpiTimeQueue) {
    uint64_t next = UINT64_MAX;
    for (uint64_t t : s.sched.times())
      if (t > s.now) next = std::min(next, t);
    for (auto* m : {&atStart, &readWrite, &nbaSynch, &atEnd, &readOnly})
      for (auto& [t, id] : *m)
        if (t > s.now && !V().callback(id)->removed) next = std::min(next, t);
    V().eachCallback([&](vpi::Callback& cb) {
      if (!vpi::isTimeReason(cb.data.reason)) return;
      if (cb.data.reason == cbNextSimTime ? ref->a == next : cb.when == ref->a) out.push_back(cb.handle);
    });
    return true;
  }
  V().eachCallback([&](vpi::Callback& cb) {
    if (vpi::isTimeReason(cb.data.reason) || vpi::isActionReason(cb.data.reason) || !cb.data.obj) return;
    Obj* target = V().obj(cb.data.obj);
    if (compare(target, ref)) out.push_back(cb.handle);
    // A cbStmt on a module is a callback on every statement in it (27.33.1.1).
    else if (cb.data.reason == cbStmt && isStmt(ref) && target->type == vpiModule &&
             target->a == moduleOf(static_cast<uint32_t>(ref->b)))
      out.push_back(cb.handle);
  });
  return true;
}

// From a net, a variable or a named event, their elements and bits (26.6.6 to 26.6.11).
bool Sim::VpiHost::iterateObject(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  uint32_t id = static_cast<uint32_t>(ref->a);
  const Object& o = s.objects[id];
  if (isArray(ref)) {
    int32_t et = elemType(id);
    if (type == et || type == vpiMemoryWord || (type == vpiReg && et == vpiReg) || type == vpiVarSelect) {
      if (type == vpiVarSelect && et != vpiVarSelect) return fail("VPI-REL", "vpi_iterate: not a variable array");
      for (uint32_t e = 0; e < o.count; ++e) out.push_back(elemHandle(id, e));
      return true;
    }
    if (type == vpiRange) {
      for (size_t d = 0; d < o.dims.size(); ++d) out.push_back(make(vpiRange, id, d + 1, 0));
      return true;
    }
    return fail("VPI-REL", "vpi_iterate: an array has no relationship " + std::to_string(type));
  }
  if (type == vpiUse && isWholeObj(ref)) {
    usesOf(id, out);
    return true;
  }
  if (type == vpiIndex) {  // 26.6.7-26.6.11: from the select's own index outward; none outside an array
    if (ref->b) {
      int64_t off = static_cast<int64_t>(ref->b) - 1;
      out.push_back(constHandle(
          LogicVec::fromInt(32, o.range.left >= o.range.right ? o.range.right + off : o.range.right - off), true));
    }
    if (ref->c) {
      std::string suf = elemSuffix(id, static_cast<uint32_t>(ref->c - 1));
      std::vector<int64_t> idx;
      for (size_t p = suf.find('['); p != std::string::npos; p = suf.find('[', p + 1))
        idx.push_back(std::strtoll(suf.c_str() + p + 1, nullptr, 10));
      for (size_t i = idx.size(); i-- > 0;) out.push_back(constHandle(LogicVec::fromInt(32, idx[i]), true));
    }
    return true;
  }
  if (type == vpiBit) {
    if (o.kind == ObjKind::Real || o.kind == ObjKind::Event)
      return fail("VPI-REL", "vpi_iterate: a real or an event has no bits");
    if (ref->b || (o.width == 1 && !o.hasRange)) return true;  // a bit or a scalar has no bits
    for (uint32_t b = o.width; b-- > 0;)
      out.push_back(make(o.kind == ObjKind::Net ? vpiNetBit : vpiRegBit, id, b + 1, ref->c));
    return true;
  }
  const int64_t bit = ref->b ? static_cast<int64_t>(ref->b) - 1 : o.width == 1 && !o.hasRange ? 0 : -1;
  if (type == vpiPorts) {  // 26.6.6 to 26.6.8: the ports of its module it is inside; a bit's port bits
    if (auto it = s.modulePorts.find(o.scope); it != s.modulePorts.end())
      for (uint32_t i = 0; i < it->second.size(); ++i) {
        const PortInfo& p = it->second[i];
        if (p.obj == id) out.push_back(ref->b == 0 ? make(vpiPort, o.scope, i) : make(vpiPortBit, o.scope, i, ref->b));
        uint32_t at = 0;
        for (size_t k = p.parts.size(); k-- > 0; at += p.parts[k].width) {
          const elab::PortPart& q = p.parts[k];
          if (q.obj != id || !meets({q.obj, 0, q.lo, q.width}, bit)) continue;
          out.push_back(bit < 0 || portWidth(o.scope, i) == 1
                            ? make(vpiPort, o.scope, i)
                            : make(vpiPortBit, o.scope, i, at + static_cast<uint64_t>(bit - q.lo) + 1));
          if (bit < 0) break;
        }
      }
    return true;
  }
  if (type == vpiPortInst) {  // ... and the ports of instances it is connected to
    portInstances(id, bit, out);
    return true;
  }
  if (type == vpiDriver || type == vpiLocalDriver || type == vpiLoad || type == vpiLocalLoad) {
    if (o.kind == ObjKind::Event) return fail("VPI-REL", "vpi_iterate: a named event has no drivers or loads");
    driversLoads(id, bit, type == vpiDriver || type == vpiLocalDriver, type == vpiLocalDriver || type == vpiLocalLoad,
                 out);
    return true;
  }
  if ((type == vpiContAssign || type == vpiContAssignBit || type == vpiPrimTerm) && o.kind != ObjKind::Event) {
    if (bit < 0 && (o.width > 1 || o.hasRange))
      return fail("VPI-REL",
                  "vpi_iterate: continuous assignments and primitive terminals are reached from scalars and bits "
                  "(IEEE 1364-2005 26.6.6 c, 26.6.7 b)");
    std::vector<Obj*> all;
    driversLoads(id, bit, true, false, all);
    driversLoads(id, bit, false, false, all);
    for (Obj* x : all)
      if (x->type == type || (type == vpiContAssign && x->type == vpiContAssignBit))
        out.push_back(x->type == type ? x : make(vpiContAssign, x->a));
    return true;
  }
  if (type == vpiPathTerm || type == vpiTchkTerm) {
    specifyTerms(type, id, out);
    return true;
  }
  return fail("VPI-REL", "vpi_iterate: this object has no relationship " + std::to_string(type));
}

bool Sim::VpiHost::iterateOther(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  switch (ref->type) {
    case vpiPort: {
      if (type != vpiBit) return fail("VPI-REL", "vpi_iterate: a port iterates vpiBit");
      for (uint32_t b = portWidth(static_cast<uint32_t>(ref->a), static_cast<uint32_t>(ref->b)); b-- > 0;)
        out.push_back(make(vpiPortBit, ref->a, ref->b, b + 1));
      return true;
    }
    case vpiSysTaskCall:
    case vpiSysFuncCall: {
      if (type != vpiArgument)
        return fail("VPI-REL", "vpi_iterate: a system task or function call iterates vpiArgument");
      if (ref->c == kBuiltinCall) {
        const Expr& x = s.exprs[ref->a];
        for (uint32_t i = 0; i < s.extra[x.b]; ++i)
          out.push_back(exprHandle(s.extra[x.b + 1 + i], static_cast<uint32_t>(ref->b)));
        return true;
      }
      const Site& st = sites[ref->a];
      for (uint32_t i = 0; i < s.extra[st.args]; ++i) {
        uint32_t e = s.extra[st.args + 1 + i];
        if (s.exprs[e].op == EOp::Empty)
          out.push_back(make(vpiOperation, e, st.scope, kExpr));
        else
          out.push_back(exprHandle(e, st.scope));
      }
      return true;
    }
    case vpiGate:
    case vpiSwitch:
    case vpiUdp: {
      if (type != vpiPrimTerm) return fail("VPI-REL", "vpi_iterate: a primitive iterates vpiPrimTerm");
      const Gate& g = s.gates[ref->a];
      for (size_t t = 0; t < g.outputs.size() + g.inputs.size(); ++t) out.push_back(make(vpiPrimTerm, ref->a, t + 1));
      return true;
    }
    case vpiContAssign:  // 26.6.24
      if (type != vpiBit && type != vpiContAssignBit)
        return fail("VPI-REL", "vpi_iterate: a continuous assignment iterates vpiBit");
      if (s.lvals[s.assigns[ref->a].lval].width > 1)
        for (uint32_t b = s.lvals[s.assigns[ref->a].lval].width; b-- > 0;)
          out.push_back(make(vpiContAssignBit, ref->a, b + 1));
      return true;
    case vpiOperation:
      if (type != vpiOperand) return fail("VPI-REL", "vpi_iterate: an operation iterates vpiOperand");
      return operands(ref, out);
    default: return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from this object");
  }
}

// One-to-many relationships (27.17)
bool Sim::VpiHost::iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  if (ref && ref->frame) {
    if (!iterate(type, ref->ref, out)) return false;
    for (Obj*& o : out) o = ofFrame(ref->frame, o);
    return true;
  }
  if (ref && ref->type == vpiFrame) {  // its automatic variables
    std::vector<Obj*> all;
    if (!iterate(type, scopeHandle(frameScope(ref)), all)) return false;
    for (Obj* o : all)
      if (Obj* own = ofFrame(ref, o); own != o) out.push_back(own);
    return true;
  }
  if (type == vpiFrame) {  // of a task or function: its activations
    if (!ref || (ref->type != vpiTask && ref->type != vpiFunction))
      return fail("VPI-REL",
                  "vpi_iterate: vpiFrame is a relationship of a task or a function (IEEE 1364-2005 26.6.20)");
    eachFrame([&](const std::shared_ptr<dig::Frame>& f) {
      if (s.routines[f->routine].scope == ref->a) out.push_back(frameHandle(f));
    });
    return true;
  }
  if (ref && type == vpiAttribute) return attrIterate(ref, out);
  if (ref && isEvSel(ref)) {
    if (type != vpiIndex)
      return fail("VPI-REL", "vpi_iterate: an event select has no relationship " + std::to_string(type));
    std::vector<uint32_t> idx;
    eventBase(static_cast<uint32_t>(ref->a), idx);
    for (size_t i = idx.size(); i-- > 0;) out.push_back(nodeExpr(static_cast<uint32_t>(ref->b), idx[i]));
    return true;
  }
  if (ref && passIterate(type, ref, out)) return !V().hasError();
  if (udpIterate(type, ref, out)) return true;
  if (ref && specifyIterate(type, ref, out)) return true;
  if (!ref) return iterateDesign(type, out);
  if (type == vpiCallback) return callbacksOf(ref, out);
  if (isStmt(ref)) return stmtIterate(type, ref, out);
  if (isScopeType(ref->type) && type == vpiStmt && (ref->type == vpiNamedBegin || ref->type == vpiNamedFork)) {
    uint32_t sc = static_cast<uint32_t>(ref->a);
    for (uint32_t c : blockStmts(s.scopes[sc].defNode)) out.push_back(stmtHandle(c, sc));
    return true;
  }
  if (isScopeType(ref->type)) return iterateScope(type, static_cast<uint32_t>(ref->a), out);
  if (ref->type == vpiGenScopeArray) {
    if (type != vpiGenScope) return fail("VPI-REL", "vpi_iterate: a generate scope array iterates vpiGenScope");
    for (uint32_t c : genElements(static_cast<uint32_t>(ref->a))) out.push_back(scopeHandle(c));
    return true;
  }
  if (ref->type == vpiModuleArray) {
    if (type != vpiModule) return fail("VPI-REL", "vpi_iterate: a module array iterates vpiModule");
    for (uint32_t c : arrayElements(static_cast<uint32_t>(ref->a))) out.push_back(scopeHandle(c));
    return true;
  }
  if (isExprHandle(ref) && ref->type != vpiSysFuncCall && ref->type != vpiOperation) {
    if (type == vpiArgument && ref->type == vpiFuncCall) {  // 26.6.18: a function call's arguments
      const Expr& x = s.exprs[ref->a];
      for (uint32_t i = 0; i < s.extra[x.b]; ++i)
        out.push_back(exprHandle(s.extra[x.b + 1 + i], static_cast<uint32_t>(ref->b)));
      return true;
    }
    return fail("VPI-REL", "vpi_iterate: an expression has no relationship " + std::to_string(type));
  }
  if (isObject(ref)) return iterateObject(type, ref, out);
  return iterateOther(type, ref, out);
}

bool Sim::VpiHost::operands(Obj* ref, std::vector<Obj*>& out) {
  uint32_t scope = static_cast<uint32_t>(ref->b);
  if (ref->c == kEdge) {
    out.push_back(nodeExpr(scope, s.ast.lhs(NodeId(ref->a))));
    return true;
  }
  if (ref->c == kEventOr) {
    for (uint32_t ev : s.ast.list(NodeId(ref->a))) out.push_back(eventExpr(ev, scope));
    return true;
  }
  if (ref->type == vpiOperation && ref->c == kDelays) {  // the delays of a primitive or continuous assignment
    auto [d, n, sc] = delaysOf(static_cast<uint32_t>(ref->b), static_cast<uint32_t>(ref->a));
    for (uint8_t i = 0; i < n; ++i) out.push_back(exprHandle(d[i], sc));
    return true;
  }
  if (ref->type == vpiOperation && ref->c == kPathDelays) {  // the delays of a module path
    for (uint32_t d : s.ast.list(NodeId(ref->a))) out.push_back(delayExpr(scope, d));
    return true;
  }
  if (ref->type == vpiOperation && ref->c == kCheckLimits) {  // the limits of a timing check
    for (uint32_t d : tchkLimits(s.timingChecks[ref->a])) out.push_back(delayExpr(scope, d));
    return true;
  }
  if (ref->type == vpiOperation && ref->c == kArrayPorts) {  // the connections of a module array
    uint32_t first = static_cast<uint32_t>(ref->a);
    for (const elab::PortBinding& pb : s.scopes[first].bindings)
      if (pb.actual) out.push_back(nodeExpr(s.scopes[first].parent, pb.actual));
    return true;
  }
  if (ref->type == vpiOperation && ref->c == kTargetConcat) {  // a concatenation as a target
    const LVal& l = s.lvals[ref->a];
    for (uint32_t i = 0; i < s.extra[l.a]; ++i) out.push_back(lvalHandle(s.extra[l.a + 1 + i], scope));
    return true;
  }
  const Expr& x = s.exprs[ref->a];
  auto add = [&](uint32_t e) {
    out.push_back(exprHandle(e, scope));
  };
  switch (x.op) {
    case EOp::Concat:
      for (uint32_t i = 0; i < s.extra[x.a]; ++i) add(s.extra[x.a + 1 + i]);
      return true;
    case EOp::Repl:  // 26.6.26: the count, then what is replicated
      if (x.node && s.kind(x.node) == NodeKind::Replicate)
        if (Obj* c = nodeExpr(scope, s.ast.lhs(NodeId(x.node)))) out.push_back(c);
      if (s.exprs[x.b].op == EOp::Concat) {  // {n{a, b}}: the operands are n, a, b
        const Expr& in = s.exprs[x.b];
        for (uint32_t i = 0; i < s.extra[in.a]; ++i) add(s.extra[in.a + 1 + i]);
      } else {
        add(x.b);
      }
      return true;
    case EOp::Cond: add(x.a), add(x.b), add(x.c); return true;
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor: add(x.a); return true;
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::Div:
    case EOp::Mod:
    case EOp::Pow:
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor:
    case EOp::LogAnd:
    case EOp::LogOr:
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe:
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr: add(x.a), add(x.b); return true;
    default: return true;
  }
}

bool Sim::VpiHost::iterateScope(int32_t type, uint32_t sc, std::vector<Obj*>& out) {
  const Scope& scope = s.scopes[sc];
  auto objectsWhere = [&](auto&& pred) {
    for (uint32_t i = 0; i < s.objects.size(); ++i)
      if (s.objects[i].scope == sc && pred(s.objects[i])) out.push_back(objHandle(i));
  };
  switch (type) {
    case vpiModule: {
      // The module instances of this scope, those of the generate blocks inside it included
      // (a generate scope is no instance: VerA, Verilog-AMS 11.2.2).
      auto walk = [&](auto&& self, uint32_t from) -> void {
        for (uint32_t c : s.scopes[from].children) {
          if (s.scopes[c].kind == ScopeKind::Module)
            out.push_back(scopeHandle(c));
          else if (s.scopes[c].kind == ScopeKind::GenBlock && scope.kind == ScopeKind::Module)
            self(self, c);
        }
      };
      walk(walk, sc);
      return true;
    }
    case vpiModuleArray:
      for (uint32_t c : scope.children)
        if (s.scopes[c].kind == ScopeKind::Module && s.scopes[c].arrayCount && s.scopes[c].arrayPos == 0)
          out.push_back(make(vpiModuleArray, c));
      return true;
    case vpiGenScopeArray: {
      std::set<std::string> seen;
      for (uint32_t c : scope.children)
        if (genMember(c) && seen.insert(genBase(c)).second)
          out.push_back(make(vpiGenScopeArray, genElements(c).front()));
      return true;
    }
    case vpiInternalScope:
      for (uint32_t c : scope.children)
        if (!(s.hideUnnamedGen && s.scopes[c].unnamedGen)) out.push_back(scopeHandle(c));
      return true;
    case vpiNamedBegin:
    case vpiNamedFork:
    case vpiTask:
    case vpiFunction:
    case vpiGenScope:
      for (uint32_t c : scope.children)
        if (scopeType(c) == type && !(s.hideUnnamedGen && s.scopes[c].unnamedGen)) out.push_back(scopeHandle(c));
      return true;
    case vpiTaskFunc:
      for (uint32_t c : scope.children)
        if (s.scopes[c].kind == ScopeKind::Task || s.scopes[c].kind == ScopeKind::Function)
          out.push_back(scopeHandle(c));
      return true;
    case vpiNet: objectsWhere([](const Object& o) { return o.kind == ObjKind::Net && o.dims.empty(); }); return true;
    case vpiNetArray:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Net && !o.dims.empty(); });
      return true;
    case vpiReg:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Reg && o.dims.empty(); });
      return true;
    case vpiRegArray:
    case vpiMemory:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Reg && !o.dims.empty(); });
      return true;
    case vpiIntegerVar:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Integer; });
      return true;
    case vpiStringVar:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::String; });
      return true;
    case vpiTimeVar:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Var && o.var == VarType::Time; });
      return true;
    case vpiRealVar: objectsWhere([](const Object& o) { return o.kind == ObjKind::Real; }); return true;
    case vpiVariables:
      objectsWhere(
          [](const Object& o) { return o.kind == ObjKind::Real || (o.kind == ObjKind::Var && o.var != VarType::Reg); });
      return true;
    case vpiNamedEvent:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Event && o.dims.empty(); });
      return true;
    case vpiNamedEventArray:
      objectsWhere([](const Object& o) { return o.kind == ObjKind::Event && !o.dims.empty(); });
      return true;
    case vpiParameter:
      for (uint32_t p = 0; p < s.params.size(); ++p)
        if (s.params[p].scope == sc && !s.params[p].specparam) out.push_back(make(vpiParameter, p));
      return true;
    case vpiSpecParam:
      for (uint32_t p = 0; p < s.params.size(); ++p)
        if (s.params[p].scope == sc && s.params[p].specparam) out.push_back(make(vpiSpecParam, p));
      return true;
    case vpiPort:
      if (scope.kind != ScopeKind::Module) return fail("VPI-REL", "vpi_iterate: only a module has ports");
      if (auto it = s.modulePorts.find(sc); it != s.modulePorts.end())
        for (size_t i = 0; i < it->second.size(); ++i) out.push_back(make(vpiPort, sc, i));
      return true;
    case vpiPrimitive:
    case vpiGate:
    case vpiSwitch:
    case vpiUdp:
      for (uint32_t g = 0; g < s.gates.size(); ++g) {
        if (s.gates[g].scope != sc) continue;
        Obj* h = primHandle(g);
        if (type == vpiPrimitive || h->type == type) out.push_back(h);
      }
      if (type == vpiPrimitive || type == vpiSwitch)
        for (uint32_t w = 0; w < s.switches.size(); ++w)
          if (s.switches[w].scope == sc && !s.switches[w].isPort) out.push_back(passHandle(w));
      return true;
    case vpiPrimitiveArray:
    case vpiGateArray:
    case vpiSwitchArray:
    case vpiUdpArray: {
      std::vector<Obj*> prims;
      iterateScope(vpiPrimitive, sc, prims);
      for (Obj* p : prims)
        if (Obj* a = arrayOfPrim(p);
            a && a->a == p->a && a->b == p->b && (type == vpiPrimitiveArray || a->type == type))
          out.push_back(a);
      return true;
    }
    case vpiContAssign:
      // The assign statements, then the net declaration assignments (26.6.24; VerA's order).
      for (NodeKind k : {NodeKind::ContinuousAssign, NodeKind::Declarator})
        for (uint32_t i = 0; i < s.assigns.size(); ++i)
          if (s.assigns[i].scope == sc && !s.assigns[i].isPort && s.assigns[i].srcObj == kNone32 && s.assigns[i].node &&
              s.kind(s.assigns[i].node) == k)
            out.push_back(make(vpiContAssign, i));
      return true;
    case vpiProcess:
    case vpiInitial:
    case vpiAlways:
      for (uint32_t i : scope.items) {
        const elab::Item& it = s.design.items[i];
        if (it.kind != elab::Item::Process) continue;
        int32_t t = s.kind(it.node) == NodeKind::AlwaysBlock ? vpiAlways : vpiInitial;
        if (type == vpiProcess || type == t) out.push_back(make(t, i));
      }
      return true;
    case vpiModPath:
      for (uint32_t p = 0; p < s.paths.size(); ++p)
        if (s.paths[p].scope == sc && firstOfPath(p)) out.push_back(make(vpiModPath, p));
      return true;
    case vpiTchk:
      for (uint32_t t = 0; t < s.timingChecks.size(); ++t)
        if (s.timingChecks[t].scope == sc) out.push_back(make(vpiTchk, t));
      return true;
    case vpiSysTaskCall: {
      // The system task enables written in this scope (not in its named blocks, which are scopes of their own).
      std::vector<uint32_t> roots;
      if (scope.kind == ScopeKind::Module) {
        for (uint32_t i : scope.items)
          if (s.design.items[i].kind == elab::Item::Process) {
            uint32_t n = s.design.items[i].node;
            roots.push_back(s.kind(n) == NodeKind::AlwaysBlock ? s.ast.rhs(NodeId(n)) : s.ast.lhs(NodeId(n)));
          }
      } else if (scope.defNode) {
        std::span<const uint32_t> kids = s.ast.list(NodeId(scope.defNode));
        if (scope.kind == ScopeKind::Block || scope.kind == ScopeKind::Fork)
          roots.push_back(scope.defNode);
        else if (!kids.empty())
          roots.push_back(kids.back());
      }
      std::vector<uint32_t> found;
      for (uint32_t r : roots)
        collectSysTasks(r, scope.kind == ScopeKind::Block || scope.kind == ScopeKind::Fork ? r : 0, found);
      for (uint32_t n : found) out.push_back(stmtHandle(n, sc));
      return true;
    }
    case vpiParamAssign:  // 26.6.12: the overrides of this instance's parameters (a = the parameter)
      for (uint32_t p = 0; p < s.params.size(); ++p)
        if (s.params[p].scope == sc &&
            (s.params[p].source == elab::Param::Ordered || s.params[p].source == elab::Param::Named))
          out.push_back(make(vpiParamAssign, p));
      return true;
    case vpiDefParam:  // the defparams written in this scope
      for (uint32_t p = 0; p < s.params.size(); ++p)
        if (s.params[p].source == elab::Param::Defparam && s.params[p].valueScope == sc)
          out.push_back(make(vpiDefParam, p));
      return true;
    case vpiTaskCall:
    case vpiFuncCall:
    case vpiSysFuncCall:
      if (type == vpiTaskCall && scope.kind == ScopeKind::Task) {  // 26.6.18: the calls of this task, wherever they are
        std::vector<Obj*> all;
        for (uint32_t i = 0; i < s.scopes.size(); ++i) callsIn(type, i, all);
        for (Obj* c : all)
          if (stmtRelation(vpiTask, c) == scopeHandle(sc)) out.push_back(c);
        V().clearError();
        return true;
      }
      if (type == vpiFuncCall && scope.kind == ScopeKind::Function) {
        std::vector<Obj*> all;
        for (uint32_t i = 0; i < s.scopes.size(); ++i) callsIn(type, i, all);
        for (Obj* c : all)
          if (s.routines[s.exprs[c->a].a].scope == sc) out.push_back(c);
        return true;
      }
      callsIn(type, sc, out);
      return true;
    case vpiAttribute:
    case vpiIODecl: return true;
    default: return fail("VPI-REL", "vpi_iterate: a scope has no relationship " + std::to_string(type));
  }
}

}  // namespace vams::dig
