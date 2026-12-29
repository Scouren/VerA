// The analog VPI host (analog_host_impl.h): nets, ports, branches.
#include "analog_host_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

#include "vams/source/file_table.h"

namespace vams::vpi {

// the Ident nodes of the module's port list
std::vector<uint32_t> AnalogHost::portNames(uint32_t inst) {
  std::vector<uint32_t> r;
  uint32_t m = moduleNode(inst);
  for (uint32_t c : ast().list(NodeId(m)))
    if (kindOf(c) == NodeKind::PortList)
      for (uint32_t pn : ast().list(NodeId(c))) {
        uint32_t u = unwrapNode(pn);
        if (kindOf(u) == NodeKind::Ident)
          r.push_back(u);
        else if (kindOf(u) == NodeKind::PortDecl)
          for (uint32_t id : ast().list(NodeId(u)))
            if (kindOf(id) == NodeKind::Ident) r.push_back(id);
      }
  return r;
}

// The instantiation that makes an instance: its Instance item (and its InstanceBody).
uint32_t AnalogHost::instanceItem(uint32_t inst, uint32_t* body) {
  const uint32_t up = insts_[inst].parent;
  if (up == UINT32_MAX) return 0;
  std::string name = insts_[inst].path.substr(insts_[inst].path.rfind('.') + 1);
  if (name.ends_with("]")) name.resize(name.rfind('['));  // an element of an array of instances
  uint32_t found = 0;
  std::function<void(NodeId)> walk = [&](NodeId n) {
    if (found || ast().kind(n) == NodeKind::AnalogBlock) return;
    if (ast().kind(n) != NodeKind::Instance) return ast().forEachChild(n, walk);
    const uint32_t b = ast().rhs(n);
    auto check = [&](uint32_t x) {
      if (kindOf(x) != NodeKind::InstanceBody || tok(ast().mainToken(NodeId(x))) != name || found) return;
      found = n.v;
      if (body) *body = x;
    };
    if (b && kindOf(b) == NodeKind::InstanceBodies)
      for (uint32_t x : ast().list(NodeId(b))) check(x);
    else if (b)
      check(b);
  };
  walk(NodeId(moduleNode(up)));
  return found;
}

// The declaration node of a name in a module: the Ident in a declaration list.
uint32_t AnalogHost::declOf(uint32_t inst, std::string_view name, NodeKind kind) {
  for (uint32_t u : itemsOf(inst)) {
    if (kindOf(u) != kind) continue;
    for (uint32_t id : ast().list(NodeId(u)))
      if ((kindOf(id) == NodeKind::Ident || kindOf(id) == NodeKind::Declarator) &&
          tok(ast().mainToken(NodeId(id))) == name)
        return id;
  }
  return 0;
}

AnalogHost::NetRef AnalogHost::netRef(const Obj* o) const {
  NetRef r;
  r.flat = o->a ? static_cast<uint32_t>(o->a - 1) : kNone32;
  if (o->b) {
    r.local = static_cast<uint32_t>(o->b - 1);
    r.bit = static_cast<int32_t>(o->c & 0xffff'ffffu) - 1;
  } else {
    r.local = home_[r.flat].first;
  }
  r.inst = r.local == kNone32 ? ownerOf(nets_[r.flat]) : locals_[r.local].inst;
  return r;
}

Obj* AnalogHost::netObj(int32_t type, uint32_t local, int32_t bit) {
  const Local& l = locals_[local];
  const uint32_t flat = l.bits.empty() ? kNone32 : l.bits[bit < 0 ? 0 : static_cast<uint32_t>(bit)];
  if (!l.vector && flat != kNone32 && home_[flat].first == local) return Vpi::get().make(type, flat + 1);
  return Vpi::get().make(type, flat == kNone32 ? 0 : flat + 1, local + 1, kLocal | static_cast<uint32_t>(bit + 1));
}

// A net a name means in a scope: its own, or one of the scopes around it in the module.
bool AnalogHost::visibleLocal(uint32_t inst, const std::string& name, uint32_t& local, int32_t& bit) const {
  for (uint32_t u = inst;; u = insts_[u].parent) {
    if (findLocal(u, name, local, bit)) return true;
    if (isModule(u)) return false;
  }
}

// `a` or `a[1]` declared in a scope.
bool AnalogHost::findLocal(uint32_t inst, const std::string& name, uint32_t& local, int32_t& bit) const {
  bit = -1;
  for (uint32_t i = 0; i < locals_.size(); ++i)
    if (locals_[i].inst == inst && locals_[i].name == name) return local = i, true;
  if (name.empty() || name.back() != ']') return false;
  const size_t at = name.rfind('[');
  for (uint32_t i = 0; i < locals_.size(); ++i) {
    if (locals_[i].inst != inst || !locals_[i].vector || name.compare(0, at, locals_[i].name) != 0) continue;
    const long index = std::strtol(name.c_str() + at + 1, nullptr, 10);
    for (int32_t b = 0; b < static_cast<int32_t>(locals_[i].bits.size()); ++b)
      if (bitIndex(locals_[i], b) == index) return local = i, bit = b, true;
  }
  return false;
}

// The net of an instance that stands for a flat net there (kNone32: none does).
Obj* AnalogHost::localNode(uint32_t inst, uint32_t flat) {
  for (uint32_t i = 0; i < locals_.size(); ++i)
    if (locals_[i].inst == inst)
      for (uint32_t b = 0; b < locals_[i].bits.size(); ++b)
        if (locals_[i].bits[b] == flat) return netObj(vpiNode, i, locals_[i].vector ? static_cast<int32_t>(b) : -1);
  return net(flat, vpiNode);
}

// the `timescale in force: 1 s without one (Verilog-AMS 10.3)
int32_t AnalogHost::timescaleAt(uint32_t at, bool precision) const {
  int32_t r = 0;
  for (const TokenStream::Mark& mk : toks().marks) {
    if (mk.token > at) break;
    if (mk.kind == TokenStream::Mark::Resetall) r = 0;
    if (mk.kind == TokenStream::Mark::Timescale) r = precision ? mk.b : mk.a;
  }
  return r;
}

// The syntax node whose place is the object's (vpiFile).
uint32_t AnalogHost::placeOf(Obj* o) {
  if (o->c == kPort) {
    std::vector<uint32_t> names = portNames(static_cast<uint32_t>(o->a));
    return o->b < names.size() ? names[o->b] : 0;
  }
  if (o->c == kVar || isVarSel(o)) return varDecl(o);
  if (o->c == kPar) return paramDecl(static_cast<uint32_t>(o->b), static_cast<uint32_t>(o->a));
  if (o->type == vpiBranch) return branchNode(static_cast<uint32_t>(o->a - 1));
  return 0;
}

// ---- ports (11.6.4) ----
// the net of the module the port is
AnalogHost::NetRef AnalogHost::portNet(uint32_t inst, uint32_t k) {
  std::vector<uint32_t> names = portNames(inst);
  NetRef r;
  r.inst = inst;
  if (k < names.size() && findLocal(inst, std::string(tok(ast().mainToken(NodeId(names[k])))), r.local, r.bit))
    r.flat = locals_[r.local].bits.empty() ? kNone32 : locals_[r.local].bits[0];
  return r;
}

Obj* AnalogHost::portHandle(int32_t type, Obj* ref) {
  const uint32_t inst = static_cast<uint32_t>(ref->a), k = static_cast<uint32_t>(ref->b);
  const NetRef n = portNet(inst, k);
  switch (type) {
    case vpiModule:
    case vpiParent:
    case vpiScope: return module(inst);
    case vpiNode: return n.local == kNone32 ? nullptr : netObj(vpiNode, n.local);
    case vpiLowConn: return n.local == kNone32 ? nullptr : netObj(vpiNet, n.local);
    case vpiHighConn: {  // none: a top module's port, or one left open
      bool byName = false;
      const uint32_t expr = connection(inst, k, byName);
      return expr ? netExpr(expr, insts_[inst].parent) : nullptr;
    }
    case vpiExpr:
      if (ref->type == vpiIODecl) return n.local == kNone32 ? nullptr : netObj(vpiNet, n.local);
      break;
    case vpiLeftRange:
    case vpiRightRange:
      if (ref->type != vpiIODecl) break;
      return whole(n) ? constant(type == vpiLeftRange ? locals_[n.local].left : locals_[n.local].right) : nullptr;
    default: break;
  }
  return failObj("VPI-REL", "vpi_handle: a port has no relationship " + std::to_string(type) + " in an analog run");
}

int32_t AnalogHost::portDirection(uint32_t inst, uint32_t k) {
  std::vector<uint32_t> names = portNames(inst);
  if (k >= names.size()) return vpiNoDirection;
  const std::string_view name = tok(ast().mainToken(NodeId(names[k])));
  int32_t found = vpiNoDirection;
  std::function<void(NodeId)> walk = [&](NodeId n) {
    if (ast().kind(n) == NodeKind::PortDecl) {
      for (uint32_t id : ast().list(n))
        if ((kindOf(id) == NodeKind::Ident || kindOf(id) == NodeKind::Declarator) &&
            tok(ast().mainToken(NodeId(id))) == name) {
          const TokenKind d = toks().kind(ast().mainToken(n));
          found = d == TokenKind::KwInput ? vpiInput : d == TokenKind::KwOutput ? vpiOutput : vpiInout;
        }
    } else if (ast().kind(n) == NodeKind::Attributed || ast().kind(n) == NodeKind::PortList ||
               n.v == moduleNode(inst)) {
      ast().forEachChild(n, walk);
    }
  };
  walk(NodeId(moduleNode(inst)));
  return found;
}

int32_t AnalogHost::portGet(int32_t prop, Obj* o) {
  const uint32_t inst = static_cast<uint32_t>(o->a), k = static_cast<uint32_t>(o->b);
  const bool port = o->type == vpiPort;
  const NetRef n = portNet(inst, k);
  const bool vector = o->type != vpiPortBit && whole(n);
  switch (prop) {
    case vpiPortIndex:
      if (port) return static_cast<int32_t>(k);
      break;
    case vpiDirection: return portDirection(inst, k);
    case vpiScalar: return !vector;
    case vpiVector: return vector;
    case vpiSize: return vector ? static_cast<int32_t>(locals_[n.local].bits.size()) : 1;
    case vpiLineNo: return nodeLine(placeOf(o->type == vpiPortBit ? Vpi::get().make(vpiPort, o->a, o->b, kPort) : o));
    case vpiConnByName:
      if (bool byName = false; port) return connection(inst, k, byName), byName;
      break;
    case vpiExplicitName:  // `.name(net)` in the module's header
      if (port) {
        std::vector<uint32_t> names = portNames(inst);
        const uint32_t t = ast().mainToken(NodeId(names[k]));
        return t > 0 && toks().kind(t - 1) == TokenKind::Dot;
      }
      break;
    default: break;
  }
  fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of a " + typeName(o->type) + " in an analog run");
  return vpiUndefined;
}

// ---- variables (11.6.10) ----
Obj* AnalogHost::varHandle(int32_t type, Obj* ref) {
  const std::vector<HDim> dims = varDims(c_.hir.modules[top_].vars[ref->a]);
  const uint32_t inst = static_cast<uint32_t>(ref->b);
  if (isVarSel(ref)) {
    if (type == vpiParent) return varObj(inst, static_cast<uint32_t>(ref->a));
    if (type == vpiIndex && dims.size() == 1) return constant(varIndex(ref)[0]);
  } else if (type == vpiParent) {
    return unit(inst);
  } else if ((type == vpiLeftRange || type == vpiRightRange) && dims.size() <= 1) {
    return dims.empty() ? nullptr : constant(type == vpiLeftRange ? dims[0].left : dims[0].right);
  }
  if (type == vpiModule || type == vpiScope) return type == vpiScope ? unit(inst) : module(inst);
  return failObj("VPI-REL", "vpi_handle: a variable has no relationship " + std::to_string(type) + " in an analog run");
}

int32_t AnalogHost::varGet(int32_t prop, Obj* o) {
  const HVar& v = c_.hir.modules[top_].vars[o->a];
  const bool array = v.isArray && !isVarSel(o);
  switch (prop) {
    case vpiSize:  // of an array its number of elements
      if (array) return static_cast<int32_t>(v.count);
      if (v.type == Type::String) {
        uint32_t cell = 0;
        if (!varCell(o, "vpi_get", cell)) return vpiUndefined;
        return static_cast<int32_t>(8 *
                                    device_->machine().stringValue(device_->machine().acceptedMemory()[cell]).size());
      }
      return v.type == Type::Integer ? 32 : 64;
    case vpiArray: return array;
    case vpiLineNo: return nodeLine(varDecl(o));
    case vpiDomain: return vpiContinuous;
    case vpiSigned: return v.type != Type::String;
    default: break;
  }
  fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of a variable in an analog run");
  return vpiUndefined;
}

// ---- nets and nodes: what they reach ----
bool AnalogHost::netIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  const NetRef n = netRef(ref);
  if (type == vpiBit) {
    if (whole(n))
      for (uint32_t b = 0; b < locals_[n.local].bits.size(); ++b)
        out.push_back(netObj(ref->type, n.local, static_cast<int32_t>(b)));
    return true;
  }
  auto isMine = [&](uint32_t flat) {  // the flat net is (a bit of) this one
    if (flat == kNone32) return false;
    if (!whole(n)) return flat == n.flat;
    const std::vector<uint32_t>& bits = locals_[n.local].bits;
    return std::find(bits.begin(), bits.end(), flat) != bits.end();
  };
  if (ref->type == vpiNode && type == vpiNet) {  // 11.6.5: the nets that meet in it, of every module
    if (whole(n)) return out.push_back(netObj(vpiNet, n.local)), true;
    for (uint32_t i = 0; i < locals_.size(); ++i)
      for (uint32_t b = 0; b < locals_[i].bits.size(); ++b)
        if (locals_[i].bits[b] == n.flat && n.flat != kNone32)
          out.push_back(netObj(vpiNet, i, locals_[i].vector ? static_cast<int32_t>(b) : -1));
    return true;
  }
  if (ref->type == vpiNode && type == vpiBranch) {
    for (uint32_t i = 0; i < branches_.size(); ++i)
      if (!branches_[i].probe && (isMine(branches_[i].pos) || isMine(branches_[i].neg))) out.push_back(branchObj(i));
    return true;
  }
  if (ref->type == vpiNet && (type == vpiPort || type == vpiPortInst)) {
    if (type == vpiPort) {  // the ports of its module it is the low connection of
      std::vector<uint32_t> names = portNames(n.inst);
      for (size_t k = 0; k < names.size() && n.local != kNone32; ++k)
        if (tok(ast().mainToken(NodeId(names[k]))) == locals_[n.local].name)
          out.push_back(Vpi::get().make(vpiPort, n.inst, k, kPort));
      return true;
    }
    for (uint32_t i = 0; i < insts_.size(); ++i) {  // the ports of instances it is the high connection of
      if (!isModule(i) || insts_[i].parent == UINT32_MAX || moduleOf(insts_[i].parent) != moduleOf(n.inst)) continue;
      for (size_t k = 0; k < portNames(i).size(); ++k) {
        bool byName = false;
        Obj* high = nullptr;
        if (const uint32_t e = connection(i, static_cast<uint32_t>(k), byName)) high = netExpr(e, insts_[i].parent);
        if (high && high->type == vpiNet && netRef(high).local == n.local && (n.bit < 0 || netRef(high).bit == n.bit))
          out.push_back(Vpi::get().make(vpiPort, i, k, kPort));
      }
    }
    return true;
  }
  return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) +
                             " in an analog run");
}

// vpiParent, vpiIndex, vpiLeftRange, vpiRightRange of a vector of branches or its element:
// false for another relation. For vpiParent `r->a` is the group's index, r null without one.
bool AnalogHost::bitRelation(int32_t type, const BranchGroup* g, uint32_t i, Obj*& r) {
  r = nullptr;
  const uint32_t group = branches_[i].group;
  if (type == vpiParent) {
    if (!g && group != kNone32) r = constant(group);
    return true;
  }
  if (type == vpiIndex) {
    if (!g && group != kNone32)
      for (size_t k = 0; k < groups_[group].members.size(); ++k)
        if (groups_[group].members[k] == i) r = constant(groups_[group].index[k]);
    return true;
  }
  if (type != vpiLeftRange && type != vpiRightRange) return false;
  if (g) r = constant(type == vpiLeftRange ? g->index.front() : g->index.back());
  return true;
}

Obj* AnalogHost::terminal(Obj* ref, bool positive) {
  const BranchGroup* g = groupOf(ref);
  auto flatOf = [&](uint32_t i) {
    const Branch& br = branches_[i];
    const uint32_t own = positive ? br.ownPos : br.ownNeg, n = positive ? br.pos : br.neg;
    return own != kNone32 ? own : n != kNone32 ? n : groundNet_;
  };
  const uint32_t i = static_cast<uint32_t>(ref->a - 1), flat = flatOf(i), inst = branches_[i].inst;
  if (flat == kNone32) return nullptr;  // the reference node: no net is it
  if (g)                                // a whole vector where the branches run along all of it
    for (uint32_t l = 0; l < locals_.size(); ++l) {
      if (locals_[l].inst != inst || !locals_[l].vector || locals_[l].bits.size() != g->members.size()) continue;
      bool all = true;
      for (size_t k = 0; k < g->members.size(); ++k) all = all && locals_[l].bits[k] == flatOf(g->members[k]);
      if (all) return netObj(vpiNode, l);
    }
  return localNode(inst, flat);
}

// The declaration of a branch, or the first contribution to an unnamed one.
uint32_t AnalogHost::branchNode(uint32_t i) {
  const Branch& br = branches_[i];
  if (!br.name.empty()) {
    const std::string_view name =
        br.group != kNone32 ? std::string_view(groups_[br.group].name) : std::string_view(br.name);
    for (uint32_t u : itemsOf(br.inst)) {
      if (kindOf(u) == NodeKind::BranchArray) u = ast().lhs(NodeId(u));
      if (kindOf(u) == NodeKind::BranchDecl && tok(ast().mainToken(NodeId(u))) == name) return u;
    }
    return 0;
  }
  const std::vector<Site> all = contribsOf(i, 0);
  return all.empty() ? 0 : all[0].node;
}

bool AnalogHost::branchIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  const BranchGroup* g = groupOf(ref);
  const uint32_t i = static_cast<uint32_t>(ref->a - 1);
  if (type == vpiBit) {
    if (g)
      for (uint32_t k : g->members) out.push_back(Vpi::get().make(ref->type, k + 1, ref->b));
    return true;
  }
  if (type == vpiContrib) {  // 11.6.7, 11.6.20
    for (uint32_t k : g ? g->members : std::vector<uint32_t>{i})
      for (const Site& at : contribsOf(k, ref->b)) out.push_back(syn(vpiContrib, at.node, at.scope));
    return true;
  }
  return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from a " + typeName(ref->type) +
                             " in an analog run");
}

}  // namespace vams::vpi
