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
  d.value = LogicVec::filled(l.width, Bit::X);   // a driver outputs x until its first update lands
  if (l.obj != kNone32) {
    const Object& o = objects[l.obj];
    if (l.index != kNone32 && !elemIndex(o, l.index, d.elem)) d.obj = kNone32;
    int64_t i = 0;
  elab::I128 wi = 0;
  (void)i;
    switch (l.op) {
      case LOp::Bit:
        if (evalIndex(l.a, wi) && o.range.offset(wi) >= 0) d.lo = static_cast<int32_t>(o.range.offset(wi));
        else d.obj = kNone32;
        break;
      case LOp::Part:
        d.lo = static_cast<int32_t>(l.a);
        break;
      case LOp::IdxPart:
        if (evalIndex(l.a, wi)) {
          d.lo = static_cast<int32_t>(std::clamp<int64_t>(o.range.indexedLow(wi, l.width, l.b != 0), INT32_MIN / 2, INT32_MAX / 2));
        } else {
          d.obj = kNone32;
        }
        break;
      default:
        break;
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
  if (e.width == 1 || (e.op != EOp::Read && e.op != EOp::PartSel && e.op != EOp::IdxPartSel && e.op != EOp::Concat) || !wideTerminals.insert(node).second) return;
  err(DiagId::DigWarning, node).arg("a " + std::to_string(e.width) + "-bit expression on a terminal of a primitive, which is one bit: only its least significant bit is connected (IEEE 1364-2005 7.1.6)");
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
  implicitNetsAllowed = true;   // 4.5: an undeclared target is an implicit net
  uint32_t l = bindLval(scope, ast.lhs(NodeId(node)), true, false);
  implicitNetsAllowed = saved;
  getpatternAllowed = kind(unwrap(ast.rhs(NodeId(node)))) == NodeKind::Call && lvals[l].op == LOp::Concat && onlyScalars(l);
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
  if (objects[to].kind == ObjKind::Net && objects[from].kind == ObjKind::Net && (objects[to].net == NetType::Wire || objects[to].net == NetType::Tri) &&
      objects[from].net != NetType::Wire && objects[from].net != NetType::Tri && objects[from].net != NetType::None) {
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
      if (in.op == SOp::Force || in.op == SOp::Release || in.op == SOp::ProcAssign || in.op == SOp::Deassign) targets(in.a);
      // SDF PORT / INTERCONNECT delays; $dumpports tells a port's drivers inside from those outside (18.4.3.2).
      if (in.op == SOp::SysTask && (in.a == static_cast<uint32_t>(elab::Sys::SdfAnnotate) || in.a == static_cast<uint32_t>(elab::Sys::Dumpports))) return;
    }
  for (const PortCandidate& pc : inputCandidates) {
    ContAssign& a = assigns[pc.assign];
    uint32_t port = pc.port, actual = rep(pc.actual);
    if (ort(port).alias != kNone32 || port == actual || a.delays || a.drivers.size() != 1) continue;
    const Object& po = objects[port];
    const Object& ao = objects[actual];
    if (po.kind != ObjKind::Net || (po.net != NetType::Wire && po.net != NetType::Tri) || po.delayNode || !po.dims.empty() || po.chargeStrength) continue;
    if (ao.kind != ObjKind::Net && ao.kind != ObjKind::Var) continue;
    if (ao.width != po.width || !ao.dims.empty() || overridden[port] || overridden[actual] || hasSpecify(po.scope)) continue;
    if (port >= objDrivers.size() || objDrivers[port].size() != 1 || objDrivers[port][0] != a.drivers[0]) continue;
    if ((port < objSwitches.size() && !objSwitches[port].empty()) || (ao.kind == ObjKind::Var && actual < objSwitches.size() && !objSwitches[actual].empty())) continue;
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
    for (std::vector<Watch>& list : watchers) std::erase_if(list, [&](const Watch& w) { return w.kind == Watch::Assign && assigns[w.id].collapsed; });
}

// Bits [lo, lo + width) of a net lvalue: what one element of an array of instances takes of a
// name, a constant select or a concatenation (7.1.6, 12.1.2). kNone32: they cannot be told.
uint32_t Sim::sliceLval(uint32_t l, uint32_t lo, uint32_t width) {
  LVal v = lvals[l];
  if (lo == 0 && width == v.width) return l;
  if (v.op == LOp::Concat) {   // the parts, most significant first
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
    v.a = v.op == LOp::Part ? v.a + lo : lo;   // a Part's offset is signed: the sum wraps right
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
  if (l.op == LOp::Part && !l.isReal && l.a == 0 && l.obj != kNone32 && objects[l.obj].dims.empty() && l.width == objects[l.obj].width) l.op = LOp::Whole;
  return lval;
}

void Sim::bindPortConnections(uint32_t parent, uint32_t child, uint32_t) {
  const std::vector<PortInfo> ports = modulePorts[child];
  // The pairing of ports and connections is the elaborator's (Scope::bindings).
  std::vector<uint32_t> actual(ports.size(), 0);
  for (const elab::PortBinding& pb : scopes[child].bindings)
    if (pb.port < actual.size()) actual[pb.port] = pb.actual;
  uint32_t arrayIndex = scopes[child].arrayPos, arrayCount = scopes[child].arrayCount;
  for (size_t i = 0; i < ports.size(); ++i) {
    if (actual[i] == 0) {
      // Left unconnected. Under `unconnected_drive an input port is pulled (19.9).
      const PortInfo& port = ports[i];
      uint8_t pull = scopes[child].unconnectedDrive;
      if (pull && port.obj != kNone32 && objects[port.obj].dir == PortDir::Input && objects[port.obj].kind == ObjKind::Net) {
        LVal lv;
        lv.op = LOp::Whole;
        lv.obj = port.obj;
        lv.width = objects[port.obj].width;
        lv.node = port.node;
        lvals.push_back(lv);
        uint32_t e = addConst(LogicVec::filled(lv.width, pull == 1 ? Bit::Zero : Bit::One), false, port.node);
        makeContAssign(child, static_cast<uint32_t>(lvals.size() - 1), e, port.node, 5, 5);
      }
      continue;
    }
    const PortInfo& port = ports[i];
    // The port as seen from inside: an object, or an expression of the module.
    PortDir dir = PortDir::None;
    uint32_t width = 1;
    bool real = false;
    std::vector<uint32_t> inside;
    if (port.obj != kNone32) {
      dir = objects[port.obj].dir;
      width = objects[port.obj].width;
      real = objects[port.obj].kind == ObjKind::Real;
    } else if (port.exprNode != 0) {
      uint32_t probe = bindLval(child, port.exprNode, false, false);
      width = lvals[probe].width;
      collectLvalReads(probe, inside);
      // The direction of the names in the port expression.
      std::vector<PathComp> comps;
      std::vector<uint32_t> stack{port.exprNode};
      while (!stack.empty()) {
        uint32_t n = unwrap(stack.back());
        stack.pop_back();
        if (kind(n) == NodeKind::Ident) {
          auto it = scopes[child].names.find(tokSym(ast.mainToken(NodeId(n))).v);
          if (it != scopes[child].names.end() && it->second.kind == Entity::Object) {
            PortDir d = objects[it->second.id].dir;
            if (dir == PortDir::None) dir = d;
            else if (d != PortDir::None && d != dir) dir = PortDir::Inout;   // mixed directions: joined bit to bit
          }
          continue;
        }
        ast.forEachChild(NodeId(n), [&](NodeId c) { stack.push_back(c.v); });
      }
    } else {
      continue;   // `.name()` in the header: a port with nothing behind it
    }
    uint32_t actualNode = actual[i];
    // Verilog-AMS 6.5.7.1: "The sizes of the ports and net must match": a net port joined
    // to a whole net. (IEEE 1364-2005 12.3.9.2 instead pads or truncates; --std=1364-*.)
    if (options.vamsRules && arrayCount <= 1 && port.obj != kNone32 && objects[port.obj].kind == ObjKind::Net && kind(unwrap(actualNode)) == NodeKind::Ident) {
      auto it = scopes[parent].names.find(tokSym(ast.mainToken(NodeId(unwrap(actualNode)))).v);
      if (it != scopes[parent].names.end() && it->second.kind == Entity::Object) {
        const Object& net = objects[it->second.id];
        if (net.kind == ObjKind::Net && !net.implicit && net.width != width) {
          err(DiagId::DigPortRule, actualNode).arg(symText(port.name))
              .arg("the sizes of the port (" + std::to_string(width) + " bits) and the net connected to it (" + std::to_string(net.width) +
                   ") shall match (Verilog-AMS 6.5.7.1; IEEE 1364-2005 12.3.9.2 extends or truncates under --std=1364-2005)");
          continue;
        }
      }
    }
    bool savedImplicit = implicitNetsAllowed;
    implicitNetsAllowed = true;
    if (dir == PortDir::Input) {
      // Like `assign port = expression` (12.3.9.1).
      uint32_t self = bindSelf(parent, actualNode, false);
      uint32_t e;
      uint32_t aw = exprs[self].width;
      if (!real && exprs[self].isReal() && arrayIndex == 0) {
        err(DiagId::DigPortRule, actualNode).arg(symText(port.name)).arg("a real expression cannot be connected to a port: pass it with $realtobits and $bitstoreal (IEEE 1364-2005 12.3.7)");
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      if (arrayCount > 1 && !real && !exprs[self].isReal() && aw != width && uint64_t(aw) != uint64_t(width) * arrayCount && !(exprs[self].op == EOp::Const && (exprs[self].flags & EF_Unsized))) {
        if (arrayIndex == 0)
          err(DiagId::DigPortRule, actualNode).arg(symText(port.name)).arg("a connection to an array of instances is as wide as the port (" + std::to_string(width) + ") or as the port times the array size (" + std::to_string(uint64_t(width) * arrayCount) + "), not " + std::to_string(aw) + " bits (IEEE 1364-2005 12.1.2)");
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      if (arrayCount > 1 && !exprs[self].isReal() && aw == width * arrayCount) {
        // An array of instances: each takes its slice, the leftmost instance the high bits (7.1.6).
        self = finish(self);
        Expr part;
        part.op = EOp::PartSel;
        part.width = width;
        part.a = self;
        part.b = static_cast<uint32_t>((arrayCount - 1 - arrayIndex) * width);
        part.node = actualNode;
        e = addExpr(part);
      } else if (real) {
        e = toRealExpr(self);
      } else if (exprs[self].isReal()) {
        e = toVecExpr(self, width, true);
      } else {
        e = fixWidth(self, std::max(width, aw), exprs[self].isSigned());
      }
      uint32_t l;
      if (port.obj != kNone32) {
        if (objects[port.obj].kind != ObjKind::Net) {
          err(DiagId::DigPortRule, port.node).arg(symText(port.name)).arg("an input port is a net; it cannot be declared as a variable (IEEE 1364-2005 12.3.3)");
          implicitNetsAllowed = savedImplicit;
          continue;
        }
        LVal lv;
        lv.op = LOp::Whole;
        lv.obj = port.obj;
        lv.width = width;
        lv.isReal = real;
        lv.node = actualNode;
        lvals.push_back(lv);
        l = static_cast<uint32_t>(lvals.size() - 1);
      } else {
        l = bindLval(child, port.exprNode, true, false);
      }
      makeContAssign(parent, l, e, actualNode);
      assigns.back().isPort = true;
      // A whole net or vector variable of the port's width, read as it is (no extension):
      // a candidate for collapsing the port onto it (collapseInputPorts).
      const uint32_t all = exprs[e].op == EOp::PartSel && exprs[e].b == 0 && exprs[exprs[e].a].op == EOp::Read && exprs[exprs[e].a].width == exprs[e].width ? exprs[e].a : e;   // `x[W-1:0]`
      if (port.obj != kNone32 && arrayCount <= 1 && !real && e == self && exprs[all].op == EOp::Read && exprs[all].width == width) {
        const Object& act = objects[exprs[all].a];
        if ((act.kind == ObjKind::Net || act.kind == ObjKind::Var) && act.dims.empty() && act.width == width && !act.isAuto)
          inputCandidates.push_back(PortCandidate{static_cast<uint32_t>(assigns.size() - 1), port.obj, exprs[all].a});
      }
    } else if (dir == PortDir::Output) {
      // Like `assign actual = port` (12.3.9.2): the actual is a net lvalue.
      uint32_t l = wholeNet(bindLval(parent, actualNode, true, false));
      // A net port on a whole net of its width collapses into one net (12.3.10), so drivers
      // keep their strengths across the port; not when specify paths delay the port.
      if (port.obj != kNone32 && objects[port.obj].kind == ObjKind::Net && arrayCount <= 1 && lvals[l].op == LOp::Whole && lvals[l].obj != kNone32 &&
          objects[lvals[l].obj].kind == ObjKind::Net && objects[lvals[l].obj].dims.empty() && lvals[l].width == width && !hasSpecify(child)) {
        aliasNets(port.obj, lvals[l].obj);
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      uint32_t src;
      if (port.obj != kNone32) src = readExpr(port.obj, actualNode);
      else src = bindSelf(child, port.exprNode, false);
      if (arrayCount > 1 && !lvals[l].isReal && lvals[l].width != width && uint64_t(lvals[l].width) != uint64_t(width) * arrayCount) {
        if (arrayIndex == 0)
          err(DiagId::DigPortRule, actualNode).arg(symText(port.name)).arg("a connection to an array of instances is as wide as the port (" + std::to_string(width) + ") or as the port times the array size (" + std::to_string(uint64_t(width) * arrayCount) + "), not " + std::to_string(lvals[l].width) + " bits (IEEE 1364-2005 12.1.2)");
        implicitNetsAllowed = savedImplicit;
        continue;
      }
      if (arrayCount > 1 && lvals[l].width == width * arrayCount)
        if (uint32_t mine = sliceLval(l, (arrayCount - 1 - arrayIndex) * width, width); mine != kNone32) l = mine;
      uint32_t e;
      if (lvals[l].isReal) e = toRealExpr(src);
      else if (exprs[src].isReal()) e = toVecExpr(src, lvals[l].width, true);
      else e = fixWidth(src, std::max(lvals[l].width, exprs[src].width), exprs[src].isSigned());
      makeContAssign(parent, l, e, actualNode);
      assigns.back().isPort = true;
      if (port.obj != kNone32) assigns.back().pathOut = port.obj;
    } else if (dir == PortDir::Inout) {
      // Both sides are one net (12.3.9.3): the port is collapsed onto the actual. A select,
      // a concatenation or a port expression joins bit to bit, both ways, like a tran.
      uint32_t l = wholeNet(bindLval(parent, actualNode, true, false));
      if (port.obj != kNone32 && lvals[l].op == LOp::Whole && lvals[l].obj != kNone32 && lvals[l].width == width && arrayCount <= 1 &&
          objects[lvals[l].obj].dims.empty() && objects[port.obj].kind == ObjKind::Net && objects[lvals[l].obj].kind == ObjKind::Net) {
        aliasNets(port.obj, lvals[l].obj);
      } else {
        uint32_t inner;
        if (port.obj != kNone32) {
          LVal lv;
          lv.op = LOp::Whole;
          lv.obj = port.obj;
          lv.width = width;
          lv.node = port.node;
          lvals.push_back(lv);
          inner = static_cast<uint32_t>(lvals.size() - 1);
        } else {
          inner = bindLval(child, port.exprNode, true, false);
        }
        if (arrayCount > 1 && lvals[l].width == width * arrayCount) {   // this element's slice of the actual
          std::vector<Terminal> all = lvalBits(l);
          std::vector<Terminal> mine(all.begin() + std::min<size_t>(all.size(), size_t(arrayCount - 1 - arrayIndex) * width),
                                     all.begin() + std::min<size_t>(all.size(), size_t(arrayCount - arrayIndex) * width));
          joinBits(child, actualNode, lvalBits(inner), mine);
        } else {
          joinBits(child, actualNode, lvalBits(inner), lvalBits(l));
        }
      }
    }
    implicitNetsAllowed = savedImplicit;
    (void)inside;
  }
}

}  // namespace vams::dig
