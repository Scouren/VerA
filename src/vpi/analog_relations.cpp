// The analog VPI host (analog_host_impl.h): scopes, vpi_handle, vpi_iterate.
#include "analog_host_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

#include "vams/source/file_table.h"

namespace vams::vpi {

// The blocks of the generate loop one is of, in order (none: it is of no loop).
std::vector<uint32_t> AnalogHost::loopBlocks(uint32_t member) const {
  std::vector<uint32_t> r;
  if (insts_[member].genvar.empty()) return r;
  for (uint32_t i = 0; i < insts_.size(); ++i)
    if (insts_[i].parent == insts_[member].parent && !insts_[i].genvar.empty() && loopName(i) == loopName(member))
      r.push_back(i);
  return r;
}

Obj* AnalogHost::scopeHandle(int32_t type, Obj* ref) {
  const uint32_t i = static_cast<uint32_t>(ref->a), up = insts_[i].parent;
  if (ref->type == vpiGenScopeArray) {
    if (type == vpiModule) return module(i);
    if (type == vpiScope || type == vpiParent) return unit(up);
  } else {
    if (type == vpiModule) return !isModule(i) ? module(i) : up == UINT32_MAX ? nullptr : module(up);
    if (type == vpiGenScopeArray && ref->type == vpiGenScope)
      return insts_[i].genvar.empty() ? nullptr : Vpi::get().make(vpiGenScopeArray, loopBlocks(i)[0]);
    if (type == vpiScope || type == vpiParent) return up == UINT32_MAX ? nullptr : unit(up);
    if (type == vpiIndex && ref->type == vpiGenScope)
      return insts_[i].genvar.empty() ? nullptr : constant(insts_[i].genvarValue);
  }
  return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) +
                                " in an analog run");
}

// The scopes in a scope: false for a relation that is not one of these.
bool AnalogHost::scopeIterate(int32_t type, uint32_t m, std::vector<Obj*>& out) {
  if (type != vpiInternalScope && type != vpiGenScope && type != vpiNamedBegin && type != vpiGenScopeArray &&
      type != vpiModule)
    return false;
  for (uint32_t i = 0; i < insts_.size(); ++i) {
    if (insts_[i].parent == UINT32_MAX) continue;
    bool in = insts_[i].parent == m;
    if (type == vpiModule)
      in = isModule(i) &&
           (in || (isModule(m) &&
                   moduleOf(insts_[i].parent) ==
                       m));  // a generate block is no instance: a module has those in its own (as in digital runs)
    else if (type == vpiGenScopeArray)
      in = in && !insts_[i].genvar.empty() && loopBlocks(i)[0] == i;
    else
      in = in && (type == vpiInternalScope || insts_[i].type == type);
    if (in) out.push_back(type == vpiGenScopeArray ? Vpi::get().make(type, i) : unit(i));
  }
  return true;
}

// ---- Host ----
Obj* AnalogHost::handle(int32_t type, Obj* ref) {
  if (isSyn(ref)) return synHandle(type, ref);
  if (ref && ref->type == vpiAttribute) {
    if (type == vpiParent) return reinterpret_cast<Obj*>(ref->c);
    return failObj("VPI-REL", "vpi_handle: an attribute has no relationship " + std::to_string(type));
  }
  if (ref && ref->c == kPort) return portHandle(type, ref);
  if (ref && ref->type == vpiPortBit) {
    if (type == vpiParent) return Vpi::get().make(vpiPort, ref->a, ref->b, kPort);
    const int32_t bit = static_cast<int32_t>(ref->c & 0xffff'ffffu);
    Obj* o = portHandle(type, Vpi::get().make(vpiPort, ref->a, ref->b, kPort));
    if (!o || (o->type != vpiNet && o->type != vpiNode)) return o;  // the module; an expression that is no net
    const NetRef n = netRef(o);
    return whole(n) && bit < static_cast<int32_t>(locals_[n.local].bits.size()) ? netObj(o->type, n.local, bit) : o;
  }
  if (ref && (ref->c == kVar || isVarSel(ref))) return varHandle(type, ref);
  if (ref && ref->c == kPar) {
    const uint32_t inst = static_cast<uint32_t>(ref->b);
    if (type == vpiModule || type == vpiScope || type == vpiParent) return module(inst);
    if (type == vpiExpr) {  // the default the declaration gives it
      const uint32_t decl = paramDecl(inst, static_cast<uint32_t>(ref->a));
      return decl ? exprObj(ast().lhs(NodeId(decl)), inst) : nullptr;
    }
    return failObj("VPI-REL", "vpi_handle: a parameter has no relationship " + std::to_string(type) +
                                  " in an analog run (11.6.12)");
  }
  if (ref && isConst(ref))
    return failObj("VPI-REL", "vpi_handle: a constant has no relationship " + std::to_string(type));
  if (isSystfObj(ref)) return systfHandle(type, ref);
  if (!ref) {
    if (type == vpiSysTfCall) return systfCurrentCall();
    return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from NULL");
  }
  switch (ref->type) {
    case vpiModule:
    case vpiGenScope:
    case vpiGenScopeArray:
    case vpiNamedBegin: return scopeHandle(type, ref);
    case vpiNet:
    case vpiNode: {
      const NetRef n = netRef(ref);
      if (type == vpiModule) return module(n.inst);
      if (type == vpiScope || (type == vpiParent && n.bit < 0)) return unit(n.inst);
      if (type == vpiParent) return netObj(ref->type, n.local);  // 11.6.5: a bit's vector
      if (type == vpiNode && ref->type == vpiNet)
        return n.local == kNone32 ? net(n.flat, vpiNode) : netObj(vpiNode, n.local, n.bit);  // 11.6.8
      if (type == vpiDiscipline) return n.flat == kNone32 ? nullptr : disciplineObj(disciplineOfNet(n.flat));
      if (type == vpiIndex && n.bit >= 0) return constant(bitIndex(locals_[n.local], n.bit));
      if ((type == vpiLeftRange || type == vpiRightRange) && whole(n))
        return constant(type == vpiLeftRange ? locals_[n.local].left : locals_[n.local].right);
      if (type == vpiIndex || type == vpiLeftRange || type == vpiRightRange) return nullptr;  // a scalar has none
      break;
    }
    case vpiBranch: {
      const uint32_t i = static_cast<uint32_t>(ref->a - 1);
      const Branch& br = branches_[i];
      const BranchGroup* g = groupOf(ref);
      if (type == vpiModule || type == vpiScope) return type == vpiScope ? unit(br.inst) : module(br.inst);
      if (type == vpiPosNode || type == vpiNegNode) return terminal(ref, type == vpiPosNode);
      if (type == vpiPotential || type == vpiFlow)
        return Vpi::get().make(vpiQuantity, ref->a, type == vpiPotential ? 1 : 2, ref->c);
      if (type == vpiDiscipline) return branchDiscipline(i);
      if (Obj* r = nullptr; bitRelation(type, g, i, r))
        return type == vpiParent ? (r ? branchGroup(static_cast<uint32_t>(r->a)) : unit(br.inst)) : r;
      break;
    }
    case vpiQuantity: {  // 11.6.7: its branch and nature; no module arrow
      const uint32_t i = static_cast<uint32_t>(ref->a - 1);
      if (type == vpiBranch) return Vpi::get().make(vpiBranch, ref->a, 0, ref->c);
      if (type == vpiNature) {
        Obj* d = branchDiscipline(i);
        return d ? natureObj(disciplineNature(static_cast<uint32_t>(d->a), ref->b == 2)) : nullptr;
      }
      if (Obj* r = nullptr; bitRelation(type, groupOf(ref), i, r)) {
        if (type != vpiParent) return r;
        if (!r) return Vpi::get().make(vpiBranch, ref->a);
        return Vpi::get().make(vpiQuantity, branchGroup(static_cast<uint32_t>(r->a))->a, ref->b, kLocal | r->a);
      }
      break;
    }
    default: break;
  }
  return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) +
                                " in an analog run");
}

Obj* AnalogHost::handleByIndex(Obj* obj, int32_t index) {
  if (isSystfObj(obj)) return systfHandleByIndex(obj, index);
  if (obj->type == vpiNet || obj->type == vpiNode || (obj->c == kPort && obj->type == vpiPort)) {
    const bool port = obj->c == kPort;
    const NetRef n = port ? portNet(static_cast<uint32_t>(obj->a), static_cast<uint32_t>(obj->b)) : netRef(obj);
    if (whole(n))
      for (int32_t b = 0; b < static_cast<int32_t>(locals_[n.local].bits.size()); ++b)
        if (bitIndex(locals_[n.local], b) == index)
          return port ? Vpi::get().make(vpiPortBit, obj->a, obj->b, kPortBit | static_cast<uint32_t>(b))
                      : netObj(obj->type, n.local, b);
    return failObj("VPI-INDEX", "vpi_handle_by_index: the object has no bit " + std::to_string(index));
  }
  if (const BranchGroup* g = obj->type == vpiBranch || obj->type == vpiQuantity ? groupOf(obj) : nullptr) {
    for (size_t k = 0; k < g->members.size(); ++k)
      if (g->index[k] == index) return Vpi::get().make(obj->type, g->members[k] + 1, obj->b);
    return failObj("VPI-INDEX", "vpi_handle_by_index: the object has no element " + std::to_string(index));
  }
  if (obj->c == kVar) return varElement(obj, std::span<const int32_t>(&index, 1));
  if (obj->type == vpiGenScopeArray) {
    for (uint32_t i : loopBlocks(static_cast<uint32_t>(obj->a)))
      if (insts_[i].genvarValue == index) return unit(i);
    return failObj("VPI-INDEX", "vpi_handle_by_index: the generate loop has no block " + std::to_string(index));
  }
  return failObj("VPI-ARG", "vpi_handle_by_index: this object has no indexed members in an analog run");
}

Obj* AnalogHost::handleByMultiIndex(Obj* obj, int32_t n, const int32_t* index) {
  if (obj->c == kVar) return varElement(obj, std::span<const int32_t>(index, static_cast<size_t>(n)));
  if (n == 1) return handleByIndex(obj, index[0]);
  return failObj("VPI-INDEX",
                 "vpi_handle_by_multi_index: the object has no members of " + std::to_string(n) + " indices");
}

Obj* AnalogHost::putValue(Obj* o, p_vpi_value v, p_vpi_time, int32_t) {
  if (isSystfObj(o)) return systfPutValue(o, v);
  if (o->c == kVar || isVarSel(o)) return putVar(o, v);
  return failObj("VPI-VALUE", "vpi_put_value: this object takes no value in an analog run");
}

Obj* AnalogHost::handleByName(const std::string& name, Obj* scope) {
  std::string full = name;
  if (scope) {
    if (!isScope(scope)) return failObj("VPI-NAME", "vpi_handle_by_name: the object is not a scope");
    full = insts_[scope->a].path + "." + name;
  }
  for (uint32_t i = 0; i < insts_.size(); ++i)
    if (insts_[i].path == full) return unit(i);
  for (uint32_t i = 0; i < insts_.size(); ++i)
    if (!insts_[i].genvar.empty() && loopName(i) == full) return Vpi::get().make(vpiGenScopeArray, i);
  // The longest instance path that prefixes the name; the rest is a name inside it.
  uint32_t in = UINT32_MAX;
  for (uint32_t i = 0; i < insts_.size(); ++i)
    if (full.size() > insts_[i].path.size() && full.starts_with(insts_[i].path + ".") &&
        (in == UINT32_MAX || insts_[i].path.size() > insts_[in].path.size()))
      in = i;
  if (in == UINT32_MAX) return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
  std::string rest = full.substr(insts_[in].path.size() + 1);
  std::string flat = insts_[in].prefix + rest;
  if (isModule(in)) {  // a port of the module is named for itself, not for its net (11.6.4)
    std::vector<uint32_t> names = portNames(in);
    for (size_t k = 0; k < names.size(); ++k)
      if (tok(ast().mainToken(NodeId(names[k]))) == rest) return Vpi::get().make(vpiPort, in, k, kPort);
  }
  uint32_t local = 0;
  int32_t bit = -1;
  if (findLocal(in, rest, local, bit)) return netObj(vpiNet, local, bit);
  for (uint32_t i = 0; i < nets_.size(); ++i)
    if (nets_[i] == flat && home_[i].first == kNone32) return net(i);
  for (uint32_t i = 0; i < branches_.size(); ++i)
    if (branches_[i].inst == in && !branches_[i].name.empty() && branches_[i].name == rest) return branchObj(i);
  for (uint32_t g = 0; g < groups_.size(); ++g)
    if (groups_[g].inst == in && groups_[g].name == rest) return branchGroup(g);
  if (Obj* v = varByName(in, rest)) return v;
  if (Vpi::get().hasError()) return nullptr;  // an index outside the variable's range
  if (Obj* p = paramByName(in, rest)) return p;
  for (size_t i = 0; i < unknowns_.size(); ++i)  // a flow that is an unknown, by its printed name: `I(out)`
    if (unknowns_[i].kind == DeviceUnknown::Flow && unknowns_[i].name == flat)
      return Vpi::get().make(vpiBranch, flowBranch(i) + 1);
  return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
}

bool AnalogHost::iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  if (ref && type == vpiAttribute) return attrIterate(ref, out);
  if (isSyn(ref)) return synIterate(type, ref, out);
  if (ref && (ref->type == vpiNet || ref->type == vpiNode)) return netIterate(type, ref, out);
  if (ref && (ref->type == vpiBranch || ref->type == vpiQuantity)) return branchIterate(type, ref, out);
  if (ref && ref->c == kPort) {
    const NetRef n = portNet(static_cast<uint32_t>(ref->a), static_cast<uint32_t>(ref->b));
    if (type != vpiBit || ref->type != vpiPort)
      return fail("VPI-REL", "vpi_iterate: a port has no relationship " + std::to_string(type) + " in an analog run");
    if (whole(n))
      for (uint32_t b = 0; b < locals_[n.local].bits.size(); ++b)
        out.push_back(Vpi::get().make(vpiPortBit, ref->a, ref->b, kPortBit | b));
    return true;
  }
  if (ref && ref->c == kVar) {
    if (type != vpiVarSelect)
      return fail("VPI-REL",
                  "vpi_iterate: a variable has no relationship " + std::to_string(type) + " in an analog run");
    const HVar& v = c_.hir.modules[top_].vars[ref->a];
    for (uint32_t k = 0; v.isArray && k < v.count; ++k)
      out.push_back(Vpi::get().make(vpiVarSelect, ref->a, ref->b, kVarSel | k));
    return true;
  }
  if (ref && ref->type == vpiModule && (type == vpiPort || type == vpiIODecl)) {
    std::vector<uint32_t> names = portNames(static_cast<uint32_t>(ref->a));
    for (size_t k = 0; k < names.size(); ++k) out.push_back(Vpi::get().make(type, ref->a, k, kPort));
    return true;
  }
  if (ref && (isScope(ref) && !isBlock(static_cast<uint32_t>(ref->a))) && type == vpiProcess) {
    processes(static_cast<uint32_t>(ref->a), out);
    return true;
  }
  if (isSystfObj(ref)) return systfIterate(type, ref, out);
  if (!ref) {
    if (type == vpiModule) {
      for (uint32_t i = 0; i < insts_.size(); ++i)
        if (insts_[i].parent == UINT32_MAX) out.push_back(module(i));
      return true;
    }
    if (type == vpiUserSystf) {
      for (Systf& f : Vpi::get().systfs()) out.push_back(f.handle);
      return true;
    }
    if (type == vpiNature) {
      for (uint32_t d : natureDecls()) out.push_back(natureObj(d));
      return true;
    }
    if (type == vpiDiscipline) {
      buildNatures();
      for (uint32_t d : disciplines_) out.push_back(disciplineObj(d));
      return true;
    }
    return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from NULL");
  }
  if (ref->type == vpiGenScopeArray && type == vpiGenScope) {
    for (uint32_t i : loopBlocks(static_cast<uint32_t>(ref->a))) out.push_back(unit(i));
    return true;
  }
  if (isScope(ref)) {
    uint32_t m = static_cast<uint32_t>(ref->a);
    if (scopeIterate(type, m, out)) return true;
    if (type == vpiStmt && isBlock(m)) return blockStmts(moduleNode(m), m, out), true;
    if (type == vpiNet || type == vpiNode) {  // in declaration order
      for (uint32_t i = 0; i < locals_.size(); ++i)
        if (locals_[i].inst == m) out.push_back(netObj(type, i));
      return true;
    }
    if (type == vpiVariables) {
      const HModule& hm = c_.hir.modules[top_];
      for (uint32_t i = 0; i < hm.vars.size(); ++i)
        if (hm.vars[i].function == kNone32 && varInst(i) == m &&
            c_.strings.str(hm.vars[i].name).find("$mx") == std::string_view::npos &&
            declOf(m, varName(i), NodeKind::VarDecl))
          out.push_back(varObj(m, i));
      return true;
    }
    if (type == vpiParameter) {
      out = paramsOf(m);
      return true;
    }
    if (type == vpiParamAssign) {
      for (const Override& o : overridesOf(m)) out.push_back(syn(vpiParamAssign, o.node, m));
      return true;
    }
    // Nothing of these kinds in an analog module; a mixed design's are the digital half's.
    if (type == vpiReg || type == vpiMemory || type == vpiNamedEvent || type == vpiContAssign || type == vpiPrimitive ||
        type == vpiModPath || type == vpiTchk || type == vpiSpecParam)
      return true;
    if (type == vpiBranch) {  // 11.6.6: the declared branches in declaration order, then the unnamed ones
      std::vector<bool> done(branches_.size(), false);
      for (uint32_t u : itemsOf(m)) {
        if (kindOf(u) != NodeKind::BranchDecl) continue;
        std::string_view name = tok(ast().mainToken(NodeId(u)));
        for (uint32_t i = 0; i < branches_.size(); ++i) {
          if (done[i] || branches_[i].inst != m || branches_[i].name.empty()) continue;
          const bool element = branches_[i].group != kNone32;
          if ((element ? groups_[branches_[i].group].name : branches_[i].name) != name) continue;
          if (element)
            for (uint32_t k : groups_[branches_[i].group].members) done[k] = true;
          done[i] = true;
          out.push_back(element ? branchGroup(branches_[i].group) : branchObj(i));
        }
      }
      for (uint32_t i = 0; i < branches_.size(); ++i)
        if (!done[i] && !branches_[i].probe && branches_[i].inst == m) out.push_back(branchObj(i));
      return true;
    }
  }
  return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) +
                             " in an analog run");
}

}  // namespace vams::vpi
