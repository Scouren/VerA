// Module instances, the ports of the module itself, and names in the text that two objects would share (gen.h).
#include <algorithm>
#include <utility>

#include "gen.h"

namespace vams::rtlil {

// ---- instances (12.3) -------------------------------------------------------------------------
void ModuleGen::moduleInstance(uint32_t parent, uint32_t child, uint32_t body) {
  const ModuleInfo& m = D.modules[D.moduleOf[child]];
  const elab::Scope& cs = sim.scopes[child];
  const std::vector<elab::PortInfo> ports = sim.modulePorts[child];
  std::vector<uint32_t> actual(ports.size(), 0);
  for (const elab::PortBinding& b : cs.bindings)
    if (b.port < actual.size()) actual[b.port] = b.actual;
  Instance inst;
  inst.type = m.name;
  inst.name = cs.path.substr(sim.scopes[M].path.size() + 1);
  inst.node = body;
  inst.attrNode = cs.instanceOf;
  if (m.blackbox) inst.paramScope = child;
  const bool saved = std::exchange(sim.implicitNetsAllowed, true);
  for (size_t i = 0; i < ports.size(); ++i) {
    if (ports[i].obj == kNone32 && ports[i].exprNode == 0) continue;
    Port port = portOf(ports[i], i);
    port.mayZ = i < m.portMayZ.size() && m.portMayZ[i];
    if (port.real) {
      refuse(body, "a port of type real");
      continue;
    }
    net.node = actual[i] ? actual[i] : body;
    Sig value;
    if (actual[i] == 0)
      value = openPort(port, cs.unconnectedDrive);
    else if (port.dir == PortDir::Input)
      value = inputPort(port, parent, child, actual[i]);
    else
      value = outputPort(port, parent, child, actual[i]);
    if (value.width) inst.ports.emplace_back("\\" + port.name, value);
  }
  sim.implicitNetsAllowed = saved;
  instances.push_back(std::move(inst));
}

// What an instance has to know of a port of its module.
ModuleGen::Port ModuleGen::portOf(const elab::PortInfo& p, size_t index) const {
  Port port;
  port.name = p.name.v ? std::string(sim.symText(p.name)) : "port$" + std::to_string(index + 1);
  port.parts = p.parts;
  if (p.obj != kNone32) {
    const Decl& o = decl(p.obj);
    port.parts = {elab::PortPart{p.obj, 0, o.width}};
    port.isSigned = o.isSigned;
    port.real = o.kind == ObjKind::Real;
  }
  for (const elab::PortPart& part : port.parts) {
    const Decl& o = decl(part.obj);
    port.width += part.width;
    port.dir = port.dir == PortDir::None ? o.dir : port.dir != o.dir ? PortDir::Inout : port.dir;
    port.pulled = port.pulled || o.net == NetType::Tri0 || o.net == NetType::Tri1;
  }
  return port;
}

// The value of an open input: the pull of its net (4.6.5) or of `unconnected_drive (19.9), else none.
Sig ModuleGen::openPort(const Port& port, uint8_t unconnectedDrive) {
  if (port.dir != PortDir::Input || (!port.pulled && !unconnectedDrive)) return {};
  std::vector<Sig> values;
  for (size_t k = port.parts.size(); k-- > 0;) {
    const NetType t = decl(port.parts[k].obj).net;
    const char bit = t == NetType::Tri0 ? '0' : t == NetType::Tri1 ? '1' : "z01"[unconnectedDrive];
    values.push_back(net.filled(port.parts[k].width, bit));
  }
  return net.concat(values);
}

// An array of instances gives each its own slice of a signal that is wide enough for all (12.1.2).
std::optional<uint32_t> ModuleGen::sliceOfArray(uint32_t child, uint32_t portWidth, uint32_t width) const {
  const elab::Scope& s = sim.scopes[child];
  if (s.arrayCount <= 1 || width != uint64_t(portWidth) * s.arrayCount) return std::nullopt;
  return (s.arrayCount - 1 - s.arrayPos) * portWidth;
}

Sig ModuleGen::inputPort(const Port& port, uint32_t parent, uint32_t child, uint32_t actual) {
  const uint32_t self = sim.bindSelf(parent, actual, false), width = sim.exprs[self].width;
  Sig v;
  if (const auto at = sliceOfArray(child, port.width, width))
    v = net.slice(ev(sim.finish(self)), *at, port.width);
  else
    v = net.slice(ev(sim.fixWidth(self, std::max(port.width, width), sim.exprs[self].isSigned())), 0, port.width);
  if (port.pulled) pulledInputs.push_back({port.name, v, actual});
  return v;
}

// Outputs and inouts are joined to the wires of the actual, or to a wire of their own where the
// sizes differ or the net is wired logic, which then drives the actual.
Sig ModuleGen::outputPort(const Port& port, uint32_t parent, uint32_t child, uint32_t actual) {
  Sig to = targetSig(sim.bindLval(parent, actual, true, false), actual);
  if (const auto at = sliceOfArray(child, port.width, to.width)) to = net.slice(to, *at, port.width);
  bool direct = to.width == port.width;
  for (const Chunk& c : net.of(to)) {
    const uint32_t obj = net.wires[c.wire].obj;
    if (port.dir == PortDir::Output && obj != kNone32 && isWiredLogic(decl(obj).net)) direct = false;
  }
  Driver d;
  d.node = actual;
  if (direct) {
    d.kind = Driver::Instance;
    d.mayZ = port.mayZ || port.dir == PortDir::Inout;
    driveSignal(to, to, d);
    return to;
  }
  if (port.dir == PortDir::Inout) {
    refuse(actual, "an inout port joined to a net of another size");
    return {};
  }
  if (port.mayZ) refuse(actual, "a tristate output joined to a net of another size or a wired net");
  const Sig own = net.whole(net.addWire(port.width));
  driveSignal(to, net.extend(own, to.width, port.isSigned), d);
  return own;
}

// An instance of a module that nobody defines: a cell by that name, for a library to fill in.
void ModuleGen::unknownInstance(uint32_t scope, uint32_t node) {
  const uint32_t nameTok = sim.ast.mainToken(NodeId(node));
  sim.errTok(DiagId::SynthBlackBox, nameTok).arg(sim.tokText(nameTok));
  std::vector<uint32_t> bodies;
  const uint32_t body = sim.ast.rhs(NodeId(node));
  if (sim.kind(body) == NodeKind::InstanceBodies)
    bodies.assign(sim.ast.list(NodeId(body)).begin(), sim.ast.list(NodeId(body)).end());
  else
    bodies.push_back(body);
  const bool saved = std::exchange(sim.implicitNetsAllowed, true);
  for (uint32_t b : bodies) {
    const std::vector<uint32_t> conns(sim.ast.list(NodeId(b)).begin(), sim.ast.list(NodeId(b)).end());
    if (!conns.empty() && sim.kind(conns[0]) == NodeKind::Range) {
      refuse(b, "an array of instances of the unknown module `" + std::string(sim.tokText(nameTok)) + "`");
      continue;
    }
    Instance inst;
    inst.type = "\\" + std::string(identName(sim.tokText(nameTok)));
    const std::string prefix =
        scope == M ? std::string() : sim.scopes[scope].path.substr(sim.scopes[M].path.size() + 1) + ".";
    inst.name = prefix + std::string(sim.symText(sim.tokSym(sim.ast.mainToken(NodeId(b)))));
    inst.node = b;
    inst.attrNode = node;
    inst.overrides = sim.ast.lhs(NodeId(node));
    inst.overrideScope = scope;
    for (size_t i = 0; i < conns.size(); ++i) {
      uint32_t e = conns[i];
      std::string name = "$" + std::to_string(i + 1);  // by position, as Yosys writes it
      if (sim.kind(e) == NodeKind::PortConn) {
        name = "\\" + std::string(identName(sim.tokText(sim.ast.mainToken(NodeId(e)))));
        e = sim.ast.lhs(NodeId(e));
      }
      if (e == 0 || sim.kind(e) == NodeKind::EmptyArg) continue;
      net.node = e;
      inst.ports.emplace_back(name, ev(sim.finish(sim.bindSelf(scope, e, false))));
    }
    instances.push_back(std::move(inst));
  }
  sim.implicitNetsAllowed = saved;
}

// ---- the module's own ports (12.3.2, 12.3.3) --------------------------------------------------
void ModuleGen::ports() {
  directPort.clear(), extraPorts.clear(), renamed.clear(), taken.clear();
  uint32_t number = 0;
  const std::vector<elab::PortInfo> infos = sim.modulePorts[M];
  for (size_t i = 0; i < infos.size(); ++i) {
    const elab::PortInfo& p = infos[i];
    if (p.obj == kNone32 && p.exprNode == 0) continue;
    ++number;
    if (p.obj != kNone32 && (!p.name.v || p.name == decl(p.obj).name) && directPort.emplace(p.obj, number).second) {
      if (decl(p.obj).kind == ObjKind::Real) refuse(p.node, "the port `" + nameOf(p.obj) + "` of type real");
      continue;
    }
    if (const elab::Entity net = sim.design.member(M, p.name);
        p.name.v && net.kind == elab::Entity::Object && !directPort.count(net.id))
      renamed[net.id] = std::string(sim.symText(p.name)) + "$net";
    ExtraPort e;
    e.name = p.name.v ? std::string(sim.symText(p.name)) : "port$" + std::to_string(i + 1);
    e.number = number;
    std::vector<elab::PortPart> parts = p.parts;
    if (p.obj != kNone32) parts = {elab::PortPart{p.obj, 0, decl(p.obj).width}};
    std::vector<Sig> sigs;
    for (size_t k = parts.size(); k-- > 0;) {
      sigs.push_back(net.slice(home(parts[k].obj), parts[k].lo, parts[k].width));
      const PortDir d = decl(parts[k].obj).dir;
      e.dir = e.dir == PortDir::None ? d : e.dir != d ? PortDir::Inout : d;
    }
    const Sig inside = net.concat(sigs);
    e.wire = net.addWire(std::max(1u, inside.width));
    if (e.dir == PortDir::Inout) {
      refuse(p.node ? p.node : p.exprNode, "a port expression with an inout port or ports of both directions");
    } else if (e.dir == PortDir::Input) {
      uint32_t at = 0;
      for (size_t k = parts.size(); k-- > 0;) {
        Driver d;
        d.obj = parts[k].obj, d.lo = parts[k].lo, d.val = net.slice(net.whole(e.wire), at, parts[k].width),
        d.node = p.exprNode ? p.exprNode : p.node;
        at += parts[k].width;
        drive(std::move(d));
      }
    } else {
      connects.push_back({net.whole(e.wire), inside, kNone32});
    }
    extraPorts.push_back(std::move(e));
  }
  separateNames();
}

// Which outputs something inside may leave undriven.
void ModuleGen::portFlags() {
  const std::unordered_set<uint32_t> tristate = tristateNets();
  const std::vector<elab::PortInfo>& infos = sim.modulePorts[M];
  for (size_t i = 0; i < infos.size(); ++i) {
    bool z = infos[i].obj != kNone32 && tristate.count(infos[i].obj);
    for (const elab::PortPart& p : infos[i].parts) z = z || tristate.count(p.obj);
    D.modules[self].portMayZ[i] = z;
  }
}

// ---- pulled inputs ----------------------------------------------------------------------------
std::unordered_set<uint32_t> ModuleGen::tristateNets() const {
  std::unordered_set<uint32_t> nets;
  for (const Cell& c : net.cells)
    if (c.op == Op::Tribuf)
      for (const Chunk& x : net.of(c.y)) nets.insert(net.wires[x.wire].obj);
  for (const Driver& d : drivers_)
    if (d.kind == Driver::Instance && d.mayZ) nets.insert(d.obj);
  return nets;
}

// The pull inside an instance acts where the net it is joined to is let go. RTLIL has no pulls,
// so such a net has to have a driver that is always on.
void ModuleGen::checkPulledInputs() {
  if (pulledInputs.empty()) return;
  const std::unordered_set<uint32_t> tristate = tristateNets();
  auto letGo = [&](const Chunk& c) {
    const uint32_t obj = c.wire == kConstWire ? kNone32 : net.wires[c.wire].obj;
    if (obj == kNone32) return false;
    const bool fromOutside = decl(obj).dir == PortDir::Input && directPort.contains(obj);
    return tristate.contains(obj) || decl(obj).dir == PortDir::Inout ||
           (decl(obj).kind == ObjKind::Net && !fromOutside && ob(obj).drivers.empty());
  };
  for (const PulledInput& p : pulledInputs)
    if (net.mayZ(p.actual) || std::ranges::any_of(net.of(p.actual), letGo))
      refuse(p.node, "a net that may have no value, joined to the pulled input `" + p.name + "`,",
             "drive it always, or pull it here");
}

// ---- names ------------------------------------------------------------------------------------
std::string ModuleGen::unique(const std::string& name) {
  std::string s = name;
  for (uint32_t k = 1; !taken.insert(s).second; ++k) s = name + "$" + std::to_string(k);
  return s;
}

// The text's names are flat: element 1 of `m` is `m[1]`, `q` of block `g` is `g.q`. An escaped
// identifier of the source can be the same (3.7.1), and then the other one gets a new name.
void ModuleGen::separateNames() {
  const std::span<const uint32_t> own(D.objects.data() + D.objectsAt[M], D.objectsAt[M + 1] - D.objectsAt[M]);
  auto special = [&](uint32_t obj) {
    return sim.symText(decl(obj).name).find_first_of(".[") != std::string_view::npos;
  };
  if (renamed.empty() && std::ranges::none_of(own, special)) return;  // nearly always
  auto plain = [&](uint32_t obj) {
    return decl(obj).scope == M && decl(obj).dims.empty() && !renamed.contains(obj);
  };
  for (const ExtraPort& p : extraPorts) taken.insert(p.name);
  for (uint32_t obj : own)
    if (plain(obj)) taken.insert(textName(obj));
  for (uint32_t obj : own) {
    if (plain(obj)) continue;
    auto all = [&] {  // its own name and those of its elements
      std::vector<std::string> names{textName(obj)};
      for (uint32_t e = 0; !decl(obj).dims.empty() && e < decl(obj).count; ++e)
        elementName(names.emplace_back(), obj, e);
      return names;
    };
    std::vector<std::string> names = all();
    for (uint32_t k = 1; std::ranges::any_of(names, [&](const std::string& s) { return taken.contains(s); }); ++k) {
      renamed[obj] = nameOf(obj) + "$" + std::to_string(k);
      names = all();
    }
    taken.insert(names.begin(), names.end());
  }
}

}  // namespace vams::rtlil
