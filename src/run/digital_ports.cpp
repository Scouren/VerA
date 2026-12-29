// Continuous assignments (IEEE 1364-2005 6.1) and port connections (12.3) as drivers of nets.
#include <algorithm>

#include "digital_sim.h"

namespace vams::dig {

// One driver per leaf of a net lvalue, most significant part first. Indices are constant.
uint32_t Sim::makeDrivers(uint32_t lval, std::vector<uint32_t>& out, uint8_t s0, uint8_t s1) {
  const LVal l = lvals[lval];
  if (l.op == LOp::Concat) {
    for (uint32_t i = 0; i < extra[l.a]; ++i) makeDrivers(extra[l.a + 1 + i], out, s0, s1);
    return l.width;
  }
  Driver d;
  d.obj = l.obj;
  d.width = l.width;
  d.str0 = s0;
  d.str1 = s1;
  d.scope = driverScope;
  d.value = LogicVec::filled(l.width, Bit::X);  // a driver outputs x until its first update lands
  if (l.obj != kNone32) {
    const Object& o = objects[l.obj];
    if (l.index != kNone32 && !elemIndex(o, l.index, d.elem)) d.obj = kNone32;
    int64_t i = 0;
    elab::I128 wi = 0;
    (void)i;
    switch (l.op) {
      case LOp::Bit:
        if (evalIndex(l.a, wi) && o.range.offset(wi) >= 0)
          d.lo = static_cast<int32_t>(o.range.offset(wi));
        else
          d.obj = kNone32;
        break;
      case LOp::Part: d.lo = static_cast<int32_t>(l.a); break;
      case LOp::IdxPart:
        if (evalIndex(l.a, wi)) {
          d.lo = static_cast<int32_t>(
              std::clamp<int64_t>(o.range.indexedLow(wi, l.width, l.b != 0), INT32_MIN / 2, INT32_MAX / 2));
        } else {
          d.obj = kNone32;
        }
        break;
      default: break;
    }
  }
  uint32_t id = static_cast<uint32_t>(drivers.size());
  drivers.push_back(std::move(d));
  if (drivers[id].obj != kNone32) {
    uint32_t o = rep(drivers[id].obj);
    drivers[id].obj = o;
    if (objDrivers.size() <= o) objDrivers.resize(objects.size());
    objDrivers[o].push_back(id);
  }
  out.push_back(id);
  return l.width;
}

void Sim::makeContAssign(uint32_t scope, uint32_t lval, uint32_t expr, uint32_t node, uint8_t s0, uint8_t s1) {
  ContAssign a;
  a.lval = lval;
  a.expr = expr;
  a.scope = scope;
  a.node = node;
  a.str0 = s0;
  a.str1 = s1;
  a.isReal = lvals[lval].isReal;
  driverScope = scope;
  makeDrivers(lval, a.drivers, s0, s1);
  uint32_t id = static_cast<uint32_t>(assigns.size());
  assigns.push_back(std::move(a));
  std::vector<uint32_t> objs;
  collectReads(expr, objs);
  std::sort(objs.begin(), objs.end());
  objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
  for (uint32_t o : objs) watch(o, Watch{Watch::Assign, id});
}

// A vector on an input terminal of a primitive, which is one bit: its least significant bit counts.
void Sim::wideTerminal(uint32_t node, uint32_t expr) {
  const Expr& e = exprs[expr];
  if (e.width == 1 || (e.op != EOp::Read && e.op != EOp::PartSel && e.op != EOp::IdxPartSel && e.op != EOp::Concat) ||
      !wideTerminals.insert(node).second)
    return;
  err(DiagId::DigWarning, node)
      .arg("a " + std::to_string(e.width) +
           "-bit expression on a terminal of a primitive, which is one bit: only its least significant bit is "
           "connected (IEEE 1364-2005 7.1.6)");
}

// A concatenation of scalar nets (Annex C.2).
bool Sim::onlyScalars(uint32_t lval) const {
  const LVal& l = lvals[lval];
  if (l.op != LOp::Concat) return l.op == LOp::Whole && l.width == 1;
  for (uint32_t i = 0; i < extra[l.a]; ++i)
    if (!onlyScalars(extra[l.a + 1 + i])) return false;
  return true;
}

void Sim::bindContAssign(uint32_t scope, uint32_t node, uint32_t strengthNode, uint32_t delayNode) {
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;  // 4.5: an undeclared target is an implicit net
  uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), true, false);
  implicitNetsAllowed = saved;
  getpatternAllowed =
      kind(unwrap(ast.rhs(NodeId(node)))) == NodeKind::Call && lvals[l].op == LOp::Concat && onlyScalars(l);
  uint32_t e = bindAssignRhs(scope, ast.rhs(NodeId(node)), lvals[l].width, lvals[l].isReal, lvals[l].isString);
  getpatternAllowed = false;
  uint8_t s0 = 6, s1 = 6;
  if (strengthNode) strengthOf(strengthNode, s0, s1);
  makeContAssign(scope, l, e, node, s0, s1);
  if (delayNode) {
    ContAssign& a = assigns.back();
    a.delays = static_cast<uint8_t>(delayExprs(scope, delayNode, a.delay));
  }
}

void Sim::aliasNets(uint32_t from, uint32_t to) {
  from = rep(from);
  to = rep(to);
  if (from == to) return;
  // 12.3.10.2: the collapsed net takes the type that dominates: a wire or tri gives way to
  // the other net's type.
  if (objects[to].kind == ObjKind::Net && objects[from].kind == ObjKind::Net &&
      (objects[to].net == NetType::Wire || objects[to].net == NetType::Tri) && objects[from].net != NetType::Wire &&
      objects[from].net != NetType::Tri && objects[from].net != NetType::None) {
    objects[to].net = objects[from].net;
    if (objects[from].chargeStrength) objects[to].chargeStrength = objects[from].chargeStrength;
  }
  ort(from).alias = to;
  if (watchers.size() < objects.size()) watchers.resize(objects.size());
  if (objDrivers.size() < objects.size()) objDrivers.resize(objects.size());
  for (const Watch& w : watchers[from]) watchers[to].push_back(w);
  watchers[from].clear();
  for (uint32_t d : objDrivers[from]) {
    drivers[d].obj = to;
    objDrivers[to].push_back(d);
  }
  objDrivers[from].clear();
  if (from < objSwitches.size() && !objSwitches[from].empty()) {
    if (objSwitches.size() <= to) objSwitches.resize(objects.size());
    for (uint32_t sw : objSwitches[from]) objSwitches[to].push_back(sw);
    objSwitches[from].clear();
  }
}

// IEEE 1364-2005 12.3.10: an input port connected to a whole net or variable of its own
// width is collapsed onto it (one object, no continuous assignment between the two, so a
// change reaches the module's processes in the same event, as output ports already do).
// Kept as an assignment where the port must stay a net of its own: something else drives
// it (port coercion), a pass switch joins it, it is forced or assigned procedurally, its
// type is not a plain wire, it has a net delay, specify blocks or SDF may delay it, a VPI
// application may look at it, or $dumpports reports it.
void Sim::collapseInputPorts() {
  if (inputCandidates.empty() || vpi) return;
  std::vector<uint8_t> overridden(objects.size(), 0);
  std::vector<uint32_t> stack;
  bool any = false;
  auto targets = [&](uint32_t lval) {
    stack.assign(1, lval);
    while (!stack.empty()) {
      const LVal& l = lvals[stack.back()];
      stack.pop_back();
      if (l.op == LOp::Concat) {
        for (uint32_t i = 0; i < extra[l.a]; ++i) stack.push_back(extra[l.a + 1 + i]);
      } else if (l.obj < overridden.size()) {
        overridden[l.obj] = 1;
        overridden[rep(l.obj)] = 1;
      }
    }
  };
  for (const Code& c : codes)
    for (const Instr& in : c.ins) {
      if (in.op == SOp::Force || in.op == SOp::Release || in.op == SOp::ProcAssign || in.op == SOp::Deassign)
        targets(in.a);
      // SDF PORT / INTERCONNECT delays; $dumpports tells a port's drivers inside from those outside (18.4.3.2).
      if (in.op == SOp::SysTask && (in.a == static_cast<uint32_t>(elab::Sys::SdfAnnotate) ||
                                    in.a == static_cast<uint32_t>(elab::Sys::Dumpports)))
        return;
    }
  for (const PortCandidate& pc : inputCandidates) {
    ContAssign& a = assigns[pc.assign];
    uint32_t port = pc.port, actual = rep(pc.actual);
    if (ort(port).alias != kNone32 || port == actual || a.delays || a.drivers.size() != 1) continue;
    const Object& po = objects[port];
    const Object& ao = objects[actual];
    if (po.kind != ObjKind::Net || (po.net != NetType::Wire && po.net != NetType::Tri) || po.delayNode ||
        !po.dims.empty() || po.chargeStrength)
      continue;
    if (ao.kind != ObjKind::Net && ao.kind != ObjKind::Var) continue;
    if (ao.width != po.width || !ao.dims.empty() || overridden[port] || overridden[actual] || hasSpecify(po.scope))
      continue;
    if (port >= objDrivers.size() || objDrivers[port].size() != 1 || objDrivers[port][0] != a.drivers[0]) continue;
    if ((port < objSwitches.size() && !objSwitches[port].empty()) ||
        (ao.kind == ObjKind::Var && actual < objSwitches.size() && !objSwitches[actual].empty()))
      continue;
    if (portPaths.count(port)) continue;
    // The assignment goes: no driver on the port, no watch on what it read (below).
    objDrivers[port].clear();
    drivers[a.drivers[0]].obj = kNone32;
    a.collapsed = true;
    any = true;
    aliasNets(port, actual);
  }
  // The watches of all of them in one pass: a clock has one per instance.
  if (any)
    for (std::vector<Watch>& list : watchers)
      std::erase_if(list, [&](const Watch& w) { return w.kind == Watch::Assign && assigns[w.id].collapsed; });
}

// Bits [lo, lo + width) of a net lvalue: what one element of an array of instances takes of a
// name, a constant select or a concatenation (7.1.6, 12.1.2). kNone32: they cannot be told.
uint32_t Sim::sliceLval(uint32_t l, uint32_t lo, uint32_t width) {
  LVal v = lvals[l];
  if (lo == 0 && width == v.width) return l;
  if (v.op == LOp::Concat) {  // the parts, most significant first
    std::vector<uint32_t> parts;
    uint32_t at = v.width;
    for (uint32_t i = 0; i < extra[v.a]; ++i) {
      uint32_t part = extra[v.a + 1 + i], w = lvals[part].width;
      at -= w;
      uint32_t from = std::max(at, lo), to = std::min(at + w, lo + width);
      if (from >= to) continue;
      uint32_t s = sliceLval(part, from - at, to - from);
      if (s == kNone32) return kNone32;
      parts.push_back(s);
    }
    if (parts.size() == 1) return parts[0];
    v.a = static_cast<uint32_t>(extra.size());
    extra.push_back(static_cast<uint32_t>(parts.size()));
    extra.append(parts.begin(), parts.end());
  } else if (v.op == LOp::Whole || v.op == LOp::Elem || v.op == LOp::Part) {
    v.a = v.op == LOp::Part ? v.a + lo : lo;  // a Part's offset is signed: the sum wraps right
    v.op = LOp::Part;
  } else {
    return kNone32;
  }
  v.width = width;
  lvals.push_back(v);
  return static_cast<uint32_t>(lvals.size() - 1);
}

// The bits of a net lvalue, least significant first; an invalid part gives none.
std::vector<Terminal> Sim::lvalBits(uint32_t lval) {
  std::vector<ResolvedLval> parts;
  resolveLval(lval, parts);
  std::vector<Terminal> bits;
  for (size_t p = parts.size(); p-- > 0;) {
    const ResolvedLval& r = parts[p];
    for (uint32_t k = 0; k < r.width; ++k) {
      if (!r.valid || objects[r.obj].kind != ObjKind::Net) {
        bits.push_back(Terminal{kNone32, 0, 0});
        continue;
      }
      bits.push_back(Terminal{r.obj, r.elem, r.lo + k});
    }
  }
  return bits;
}

// Joins two lists of net bits pairwise, from the least significant, by always-on
// non-resistive pass connections (an inout port that is not one whole net).
void Sim::joinBits(uint32_t scope, uint32_t node, const std::vector<Terminal>& a, const std::vector<Terminal>& b) {
  for (size_t k = 0; k < a.size() && k < b.size(); ++k) {
    if (a[k].obj == kNone32 || b[k].obj == kNone32) continue;
    SwitchRt sw;
    sw.scope = scope;
    sw.node = node;
    sw.a = a[k];
    sw.b = b[k];
    sw.state = 1;
    sw.isPort = true;
    uint32_t id = static_cast<uint32_t>(switches.size());
    switches.push_back(sw);
    for (uint32_t o : {sw.a.obj, sw.b.obj}) {
      if (objSwitches.size() <= o) objSwitches.resize(objects.size());
      objSwitches[o].push_back(id);
    }
  }
}

// `.q(q[W-1:0])`, all the bits of a net: the net.
uint32_t Sim::wholeNet(uint32_t lval) {
  LVal& l = lvals[lval];
  if (l.op == LOp::Part && !l.isReal && l.a == 0 && l.obj != kNone32 && objects[l.obj].dims.empty() &&
      l.width == objects[l.obj].width)
    l.op = LOp::Whole;
  return lval;
}

// What a port expression (`.p({a, b[3]})`) is from inside: the direction of the names in it; mixed ones are joined bit to
// bit, as an inout.
elab::PortDir Sim::portExpressionDir(uint32_t child, uint32_t exprNode) {
  PortDir dir = PortDir::None;
  std::vector<uint32_t> stack{exprNode};
  while (!stack.empty()) {
    const uint32_t n = unwrap(stack.back());
    stack.pop_back();
    if (kind(n) != NodeKind::Ident) {
      ast.forEachChild(NodeId(n), [&](NodeId c) { stack.push_back(c.v); });
      continue;
    }
    auto it = scopes[child].names.find(tokSym(ast.mainToken(NodeId(n))).v);
    if (it == scopes[child].names.end() || it->second.kind != Entity::Object) continue;
    const PortDir d = objects[it->second.id].dir;
    if (dir == PortDir::None)
      dir = d;
    else if (d != PortDir::None && d != dir)
      dir = PortDir::Inout;
  }
  return dir;
}

// An input port left unconnected under `unconnected_drive is pulled (19.9).
void Sim::pullUnconnected(uint32_t child, const PortInfo& port) {
  const uint8_t pull = scopes[child].unconnectedDrive;
  if (!pull || port.obj == kNone32 || objects[port.obj].dir != PortDir::Input || objects[port.obj].kind != ObjKind::Net)
    return;
  const Bit value = pull == 1 ? Bit::Zero : Bit::One;
  const uint32_t e = addConst(LogicVec::filled(objects[port.obj].width, value), false, port.node);
  makeContAssign(child, wholeLval(port.obj, port.node), e, port.node, 5, 5);
}

// Verilog-AMS 6.5.7.1: "The sizes of the ports and net must match": a net port joined to a whole net. (IEEE 1364-2005
// 12.3.9.2 instead pads or truncates; --std=1364-*.) False: they do not, and it was reported.
bool Sim::portSizesMatch(const PortJoin& j) {
  if (!options.vamsRules || j.count > 1 || j.port.obj == kNone32 || objects[j.port.obj].kind != ObjKind::Net)
    return true;
  const uint32_t name = unwrap(j.actual);
  if (kind(name) != NodeKind::Ident) return true;
  auto it = scopes[j.parent].names.find(tokSym(ast.mainToken(NodeId(name))).v);
  if (it == scopes[j.parent].names.end() || it->second.kind != Entity::Object) return true;
  const Object& net = objects[it->second.id];
  if (net.kind != ObjKind::Net || net.implicit || net.width == j.width) return true;
  err(DiagId::DigPortRule, j.actual)
      .arg(symText(j.port.name))
      .arg("the sizes of the port (" + std::to_string(j.width) + " bits) and the net connected to it (" +
           std::to_string(net.width) +
           ") shall match (Verilog-AMS 6.5.7.1; IEEE 1364-2005 12.3.9.2 extends or truncates under --std=1364-2005)");
  return false;
}

// A connection of an array of instances is as wide as the port, for every instance, or as all their ports together
// (7.1.6, 12.1.2). False: it is neither, and it was reported (once).
bool Sim::fitsArray(const PortJoin& j, uint32_t width) {
  if (j.count <= 1 || width == j.width || uint64_t(width) == j.allWidth()) return true;
  if (j.index == 0)
    err(DiagId::DigPortRule, j.actual)
        .arg(symText(j.port.name))
        .arg("a connection to an array of instances is as wide as the port (" + std::to_string(j.width) +
             ") or as the port times the array size (" + std::to_string(j.allWidth()) + "), not " +
             std::to_string(width) + " bits (IEEE 1364-2005 12.1.2)");
  return false;
}

// Like `assign port = expression` (12.3.9.1).
void Sim::joinInput(const PortJoin& j) {
  const PortInfo& port = j.port;
  const uint32_t self = bindSelf(j.parent, j.actual, false), width = exprs[self].width;
  const bool realValue = exprs[self].isReal(),
             unsizedConst = exprs[self].op == EOp::Const && (exprs[self].flags & EF_Unsized);
  if (!j.real && realValue && j.index == 0) {
    err(DiagId::DigPortRule, j.actual)
        .arg(symText(port.name))
        .arg(
            "a real expression cannot be connected to a port: pass it with $realtobits and $bitstoreal (IEEE 1364-2005 "
            "12.3.7)");
    return;
  }
  if (!j.real && !realValue && !unsizedConst && !fitsArray(j, width)) return;
  uint32_t e;
  if (j.count > 1 && !realValue && uint64_t(width) == j.allWidth()) {  // each instance takes its slice (7.1.6)
    Expr part;
    part.op = EOp::PartSel;
    part.width = j.width;
    part.a = finish(self);
    part.b = j.sliceAt();
    part.node = j.actual;
    e = addExpr(part);
  } else if (j.real) {
    e = toRealExpr(self);
  } else if (realValue) {
    e = toVecExpr(self, j.width, true);
  } else {
    e = fixWidth(self, std::max(j.width, width), exprs[self].isSigned());
  }
  if (port.obj != kNone32 && objects[port.obj].kind != ObjKind::Net) {
    err(DiagId::DigPortRule, port.node)
        .arg(symText(port.name))
        .arg("an input port is a net; it cannot be declared as a variable (IEEE 1364-2005 12.3.3)");
    return;
  }
  makeContAssign(j.parent,
                 port.obj != kNone32 ? wholeLval(port.obj, j.actual) : bindLval(j.child, port.exprNode, true, false), e,
                 j.actual);
  assigns.back().isPort = true;
  // A whole net or vector variable of the port's width, read as it is (no extension; `x[W-1:0]` too): a candidate for
  // collapsing the port onto it (collapseInputPorts).
  const Expr& x = exprs[e];
  const uint32_t all =
      x.op == EOp::PartSel && x.b == 0 && exprs[x.a].op == EOp::Read && exprs[x.a].width == x.width ? x.a : e;
  if (port.obj == kNone32 || j.count > 1 || j.real || e != self || exprs[all].op != EOp::Read ||
      exprs[all].width != j.width)
    return;
  const Object& act = objects[exprs[all].a];
  if ((act.kind == ObjKind::Net || act.kind == ObjKind::Var) && act.dims.empty() && act.width == j.width && !act.isAuto)
    inputCandidates.push_back(PortCandidate{static_cast<uint32_t>(assigns.size() - 1), port.obj, exprs[all].a});
}

// Like `assign actual = port` (12.3.9.2): the actual is a net lvalue.
void Sim::joinOutput(const PortJoin& j) {
  const PortInfo& port = j.port;
  uint32_t l = wholeNet(bindLval(j.parent, j.actual, true, false));
  // A net port on a whole net of its width collapses into one net (12.3.10), so drivers keep their strengths across the
  // port; not when specify paths delay the port.
  if (isOneNet(j, l) && !hasSpecify(j.child)) {
    aliasNets(port.obj, lvals[l].obj);
    return;
  }
  const uint32_t src = port.obj != kNone32 ? readExpr(port.obj, j.actual) : bindSelf(j.child, port.exprNode, false);
  if (!lvals[l].isReal && !fitsArray(j, lvals[l].width)) return;
  if (j.count > 1 && uint64_t(lvals[l].width) == j.allWidth())
    if (const uint32_t mine = sliceLval(l, j.sliceAt(), j.width); mine != kNone32) l = mine;
  uint32_t e;
  if (lvals[l].isReal)
    e = toRealExpr(src);
  else if (exprs[src].isReal())
    e = toVecExpr(src, lvals[l].width, true);
  else
    e = fixWidth(src, std::max(lvals[l].width, exprs[src].width), exprs[src].isSigned());
  makeContAssign(j.parent, l, e, j.actual);
  assigns.back().isPort = true;
  if (port.obj != kNone32) assigns.back().pathOut = port.obj;
}

// Both sides are one net (12.3.9.3): the port is collapsed onto the actual. A select, a concatenation or a port expression
// joins bit to bit, both ways, like a tran.
void Sim::joinInout(const PortJoin& j) {
  const uint32_t l = wholeNet(bindLval(j.parent, j.actual, true, false));
  if (isOneNet(j, l)) {
    aliasNets(j.port.obj, lvals[l].obj);
    return;
  }
  const uint32_t inner =
      j.port.obj != kNone32 ? wholeLval(j.port.obj, j.port.node) : bindLval(j.child, j.port.exprNode, true, false);
  std::vector<Terminal> bits = lvalBits(l);
  if (j.count > 1 && uint64_t(lvals[l].width) == j.allWidth()) {  // this instance's slice, most significant bit first
    const size_t from = std::min<size_t>(bits.size(), size_t(j.count - 1 - j.index) * j.width);
    const size_t to = std::min<size_t>(bits.size(), from + j.width);
    bits = std::vector<Terminal>(bits.begin() + static_cast<std::ptrdiff_t>(from),
                                 bits.begin() + static_cast<std::ptrdiff_t>(to));
  }
  joinBits(j.child, j.actual, lvalBits(inner), bits);
}

// Whether port and target `l` are a whole net each, of one width.
bool Sim::isOneNet(const PortJoin& j, uint32_t l) const {
  const LVal& to = lvals[l];
  return j.port.obj != kNone32 && objects[j.port.obj].kind == ObjKind::Net && j.count <= 1 && to.op == LOp::Whole &&
         to.obj != kNone32 && objects[to.obj].kind == ObjKind::Net && objects[to.obj].dims.empty() &&
         to.width == j.width;
}

// The connections of a module instance (12.3). The pairing of ports and connections is the elaborator's (Scope::bindings).
void Sim::bindPortConnections(uint32_t parent, uint32_t child) {
  const std::vector<PortInfo> ports = modulePorts[child];
  std::vector<uint32_t> actual(ports.size(), 0);
  for (const elab::PortBinding& pb : scopes[child].bindings)
    if (pb.port < actual.size()) actual[pb.port] = pb.actual;
  const bool savedImplicit = implicitNetsAllowed;
  for (size_t i = 0; i < ports.size(); ++i) {
    const PortInfo& port = ports[i];
    if (actual[i] == 0) {
      pullUnconnected(child, port);
      continue;
    }
    if (port.obj == kNone32 && port.exprNode == 0) continue;  // `.name()` in the header: a port with nothing behind it
    PortJoin j{port, parent, child, actual[i], scopes[child].arrayPos, scopes[child].arrayCount};
    PortDir dir;
    if (port.obj != kNone32) {
      dir = objects[port.obj].dir;
      j.width = objects[port.obj].width;
      j.real = objects[port.obj].kind == ObjKind::Real;
    } else {
      dir = portExpressionDir(child, port.exprNode);
      j.width = lvals[bindLval(child, port.exprNode, false, false)].width;
    }
    if (!portSizesMatch(j)) continue;
    implicitNetsAllowed = true;
    if (dir == PortDir::Input)
      joinInput(j);
    else if (dir == PortDir::Output)
      joinOutput(j);
    else if (dir == PortDir::Inout)
      joinInout(j);
    implicitNetsAllowed = savedImplicit;
  }
}

}  // namespace vams::dig
