// One module: its declarations and diagnostics, its items (assignments, gates, the rest by file), and
// ModuleGen::run, where the work on a module starts (gen.h).
#include <algorithm>
#include <utility>

#include "gen.h"

namespace vams::rtlil {

using elab::Item;

// ---- diagnostics ------------------------------------------------------------------------------
void ModuleGen::refuse(uint32_t node, const std::string& what, const std::string& why) {
  failed = true;
  if (restart || !reported.insert((uint64_t(node) << 32) | (std::hash<std::string>{}(what) & 0xFFFF'FFFFu)).second)
    return;
  sim.err(DiagId::SynthRefused, node).arg(what).arg(why.empty() ? std::string() : ": " + why);
}
void ModuleGen::ignored(uint32_t node, const std::string& what) {
  if (!ignoredKinds.insert(what).second) return;
  sim.err(DiagId::SynthIgnored, node).arg(what).arg(sim.symText(sim.scopes[M].moduleName));
}
void ModuleGen::mismatch(uint32_t node, const std::string& what) {
  if (restart || !reported.insert((uint64_t(node) << 32) | (std::hash<std::string>{}(what) & 0xFFFF'FFFFu)).second)
    return;
  sim.err(DiagId::SynthMismatch, node).arg(what);
}

// ---- declarations -----------------------------------------------------------------------------
ModuleGen::Obj& ModuleGen::ob(uint32_t obj) {
  auto [it, fresh] = objIndex.emplace(obj, static_cast<uint32_t>(objs.size()));
  if (fresh) {
    objs.emplace_back();
    const Decl& o = decl(obj);
    objs.back().memory = o.kind == ObjKind::Var && !o.dims.empty() && !isLocal(obj) && !forceRegs.count(obj) &&
                         !D.hasAttribute(o.node, "mem2reg");
  }
  return objs[it->second];
}

Sig ModuleGen::home(uint32_t obj) {
  Obj& x = ob(obj);
  const Decl& o = decl(obj);
  if (x.home == kNone32) {
    x.home = static_cast<uint32_t>(net.wires.size());
    for (uint32_t e = 0; e < o.count; ++e) {
      const uint32_t w = net.addWire(o.width);
      net.wires[w].obj = obj, net.wires[w].elem = e;
      net.wires[w].stale = isLocal(obj);
    }
  }
  if (o.count == 1) return net.whole(x.home);
  std::vector<Chunk> cs(o.count);
  for (uint32_t e = 0; e < o.count; ++e) cs[e] = Chunk{x.home + e, 0, o.width};
  return net.make(cs);
}

std::string ModuleGen::nameOf(uint32_t obj) const {
  const Decl& o = decl(obj);
  std::string s;
  const std::string &path = sim.scopes[o.scope].path, &own = sim.scopes[M].path;
  if (o.scope != M && path.size() > own.size() + 1) s = path.substr(own.size() + 1) + ".";
  return s + std::string(sim.symText(o.name));
}

// An array that turned out not to be a memory: the module is built again with registers.
void ModuleGen::toRegisters(uint32_t obj, uint32_t node, const char* why) {
  if (totalWidth(obj) > (1u << 18)) {
    refuse(node, "the memory `" + nameOf(obj) + "`, which " + why + ",",
           "it would need " + std::to_string(totalWidth(obj)) + " registers");
    live = false;
    return;
  }
  forceRegs.insert(obj);
  restart = true;
}

// ---- items ------------------------------------------------------------------------------------
// A function or task that reads a signal which is not among its arguments: `@*` and a
// continuous assignment do not wait for it.
void ModuleGen::hidden(uint32_t node) {
  std::vector<uint32_t> names;
  for (uint32_t o : hiddenReads)
    if (!outsideReads.count(o)) names.push_back(o);
  std::sort(names.begin(), names.end());
  std::string text;
  for (uint32_t o : names) text += (text.empty() ? "`" : ", `") + nameOf(o) + "`";
  if (!text.empty())
    mismatch(node,
             "a function or task called here reads " + text +
                 " beside its arguments: a simulation does not run this again when it changes, the netlist follows it");
}

void ModuleGen::item(const Item& it) {
  net.node = it.node;
  mode = Mode::Expression;
  switch (it.kind) {
    case Item::Process: process(it.scope, it.node); break;
    case Item::Assign: {
      if (sim.kind(it.node) != NodeKind::AssignGroup) {
        continuousAssign(it.scope, it.node, 0);
        break;
      }
      uint32_t strength = 0;
      for (uint32_t c : sim.ast.list(NodeId(it.node))) {
        if (sim.kind(c) == NodeKind::Strength)
          strength = c;
        else if (sim.kind(c) == NodeKind::Delay)
          ignored(c, "the delay of a continuous assignment");
        else if (sim.kind(c) == NodeKind::ContinuousAssign)
          continuousAssign(it.scope, c, strength);
      }
      break;
    }
    case Item::NetInit: {  // wire w = expr;
      const Decl& o = decl(it.aux);
      if (o.kind == ObjKind::Real) return refuse(it.node, "a net of type real");
      if (o.delayNode) ignored(o.delayNode, "the delay of a continuous assignment");
      Driver d;
      d.obj = it.aux;
      d.node = it.node;
      if (it.aux2) sim.strengthOf(it.aux2, d.s0, d.s1);
      const uint32_t w = o.width;
      outsideReads.clear(), hiddenReads.clear();
      d.val = net.slice(ev(sim.bindAssignRhs(it.scope, sim.ast.list(NodeId(it.node)).back(), w, false)), 0, w);
      hidden(it.node);
      drive(std::move(d));
      break;
    }
    case Item::VarInit: initialValue(it.scope, it.node, it.aux); break;
    case Item::Gate: gate(it.scope, it.node); break;
    case Item::UdpInstance: {
      const uint32_t body = it.aux2 ? it.aux2 : sim.ast.rhs(NodeId(it.node));
      if (sim.kind(body) == NodeKind::InstanceBodies)
        for (uint32_t b : sim.ast.list(NodeId(body))) udpInstance(it.scope, it.node, b, it.aux);
      else
        udpInstance(it.scope, it.node, body, it.aux);
      break;
    }
    case Item::ModuleInstance: moduleInstance(it.scope, it.aux, it.node); break;
    case Item::Specify: ignored(it.node, "a specify block"); break;
    case Item::Analog: refuse(it.node, "an analog block"); break;
    case Item::Other: refuse(it.node, "this construct"); break;
  }
}

void ModuleGen::continuousAssign(uint32_t scope, uint32_t node, uint32_t strengthNode) {
  const bool saved = std::exchange(sim.implicitNetsAllowed, true);
  const uint32_t l = sim.bindLval(scope, sim.ast.lhs(NodeId(node)), true, false);
  sim.implicitNetsAllowed = saved;
  if (sim.lvals[l].isReal) return refuse(node, "an assignment to a net of type real");
  Driver d;
  d.node = node;
  if (strengthNode) sim.strengthOf(strengthNode, d.s0, d.s1);
  net.node = node;
  outsideReads.clear(), hiddenReads.clear();
  const Sig v = ev(sim.bindAssignRhs(scope, sim.ast.rhs(NodeId(node)), sim.lvals[l].width, false));
  hidden(node);
  driveSignal(targetSig(l, node), net.slice(v, 0, sim.lvals[l].width), d);
}

// ---- the module -------------------------------------------------------------------------------
void ModuleGen::build() {
  net.clear();
  objIndex.clear(), objs.clear(), drivers_.clear(), connects.clear(), instances.clear(), pulledInputs.clear();
  stmts.assign(1, Stmt{}), list.clear(), texts.clear(), routineBody.clear();
  roms.clear(), romOf.clear(), memInit.clear(), memPorts.clear(), memVariable.clear(), initVal.clear(),
      clockedReads.clear();
  restart = failed = false;
  processId = 0;
  if (cur.size() < sim.objects.size() * 2) {
    cur.resize(sim.objects.size() * 2);
    stampOf.resize(cur.size(), 0), slotOf.resize(cur.size(), 0);
  }
  resetState();
  ports();
  // Initial values first: a process may read what they leave in a memory that is never written.
  const std::span<const uint32_t> items(D.items.data() + D.itemsAt[M], D.itemsAt[M + 1] - D.itemsAt[M]);
  auto isInitial = [&](const Item& it) {
    return it.kind == Item::VarInit || (it.kind == Item::Process && sim.kind(it.node) == NodeKind::InitialBlock);
  };
  for (bool declared : {true, false})  // a declaration's value comes before any initial block's
    for (uint32_t i : items) {
      const Item it = sim.design.items[i];
      if (isInitial(it) && (it.kind == Item::VarInit) == declared && !restart) item(it);
    }
  for (uint32_t i : items) {
    const Item it = sim.design.items[i];
    if (!isInitial(it) && !restart) item(it);
  }
  if (auto it = D.unknown.find(M); it != D.unknown.end())
    for (uint32_t i : it->second)
      if (!restart) unknownInstance(sim.unknown[i].first, sim.unknown[i].second);
  if (restart) return;
  const std::span<const uint32_t> own(D.objects.data() + D.objectsAt[M], D.objectsAt[M + 1] - D.objectsAt[M]);
  // An array that is only ever accessed with constant indices is a set of registers.
  for (uint32_t obj : own) {
    const auto it = objIndex.find(obj);
    if (it == objIndex.end() || !objs[it->second].memory || !objs[it->second].written || totalWidth(obj) > (1u << 12))
      continue;
    bool variable = memVariable.count(obj) != 0;
    for (const Cell& c : net.cells) variable = variable || (c.op == Op::Memrd && c.aux == obj && !net.isConst(c.in[0]));
    if (!variable) toRegisters(obj, decl(obj).node, "");
  }
  if (restart) return;
  for (uint32_t obj : own) {
    const Decl& o = decl(obj);
    if (o.kind == ObjKind::Real || o.kind == ObjKind::Event) continue;
    if (o.kind == ObjKind::Var && o.dir != PortDir::None && !o.isPort) continue;
    if (!ob(obj).memory) resolve(obj);
  }
  constantDrives();
  checkPulledInputs();
  // A variable assigned with `=` at a clock edge and read by another process at one: the
  // simulation may read the new value, the netlist reads the old one.
  for (auto [obj, reader] : clockedReads) {
    Obj& x = ob(obj);
    if (x.blockingIn == kNone32 || x.blockingIn == reader || x.raceReported) continue;
    x.raceReported = true;
    mismatch(decl(obj).node, "`" + nameOf(obj) +
                                 "` is assigned with `=` in one clocked process and read in another: a race in "
                                 "simulation; the netlist reads the value before the edge");
  }
}

void ModuleGen::run(std::string& out) {
  if (D.modules[self].blackbox) {
    write(out);
    return;
  }
  for (int round = 0; round < 1000; ++round) {
    build();
    if (!restart) break;
  }
  D.modules[self].portMayZ.assign(sim.modulePorts[M].size(), 0);
  if (failed) return;
  portFlags();
  markLive();
  write(out);
}

}  // namespace vams::rtlil
