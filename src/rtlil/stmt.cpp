// Statements of processes, tasks and functions, executed on signals (gen.h).
#include <algorithm>
#include <bit>
#include <fstream>
#include <sstream>

#include "gen.h"
#include "vams/base/stack_limit.h"

namespace vams::rtlil {

using elab::Sys;

namespace {
constexpr uint32_t kMaxIterations = 1u << 22;  // of a loop whose condition is constant
constexpr uint32_t kMaxGuarded = 4096;         // ... of one whose condition is a signal
constexpr uint32_t kMaxCallDepth = 2000;
constexpr uint32_t kLoopScope = kNone32 - 1;  // a Target no `disable` names
constexpr size_t kTableValues = 8;            // the fewest values of a `case` that is made a table
}  // namespace

// ---- compiling: names bound once, however often a loop runs -----------------------------------
uint32_t ModuleGen::unsupported(uint32_t scope, uint32_t node, const std::string& what) {
  Stmt s;
  s.kind = Stmt::Unsupported;
  s.node = node, s.scope = scope;
  s.a = static_cast<uint32_t>(texts.size());
  texts.push_back(what);
  stmts.push_back(s);
  return static_cast<uint32_t>(stmts.size() - 1);
}

uint32_t ModuleGen::compile(uint32_t scope, uint32_t node) {
  if (node == 0) return 0;
  uint8_t flags = 0;
  while (sim.kind(node) == NodeKind::Attributed) {
    for (uint32_t s : sim.ast.list(NodeId(sim.ast.lhs(NodeId(node))))) {
      const std::string_view name = sim.tokText(sim.ast.mainToken(NodeId(s)));
      if (name != "full_case" && name != "parallel_case") continue;
      elab::Value v;
      if (sim.ast.lhs(NodeId(s)) && sim.constValue(scope, sim.ast.lhs(NodeId(s)), v, true) && !v.isReal && v.v.isZero())
        continue;
      flags |= name == "full_case" ? 4 : 8;
    }
    node = sim.ast.rhs(NodeId(node));
  }
  const Ast& ast = sim.ast;
  Stmt s;
  s.node = node, s.scope = scope;
  auto done = [&] {
    stmts.push_back(s);
    return static_cast<uint32_t>(stmts.size() - 1);
  };
  switch (sim.kind(node)) {
    case NodeKind::ParBlock: return unsupported(scope, node, "a `fork` ... `join` block");
    case NodeKind::Block: {
      auto found = sim.blockScopes.find((uint64_t(scope) << 32) | node);
      const uint32_t inner = found != sim.blockScopes.end() ? found->second : scope;
      std::vector<uint32_t> body{0};
      for (uint32_t c : ast.list(NodeId(node))) {
        const NodeKind k = sim.kind(sim.unwrap(c));
        if (k == NodeKind::Label || k == NodeKind::WireDecl || k == NodeKind::VarDecl || k == NodeKind::EventDecl ||
            k == NodeKind::ParamGroup)
          continue;
        if (uint32_t x = compile(inner, c)) {
          body.push_back(x);
          s.leaves = s.leaves || stmts[x].leaves;
        }
      }
      body[0] = static_cast<uint32_t>(body.size() - 1);
      if (body[0] == 0) return 0;
      if (body[0] == 1 && inner == scope) return body[1];
      s.kind = Stmt::Block;
      s.a = static_cast<uint32_t>(list.size());
      s.b = inner == scope ? kNone32 : inner;
      list.insert(list.end(), body.begin(), body.end());
      return done();
    }
    case NodeKind::If:
    case NodeKind::IfElse: {
      s.kind = Stmt::If;
      s.a = sim.bindCondition(scope, ast.lhs(NodeId(node)));
      if (sim.kind(node) == NodeKind::If) {
        s.b = compile(scope, ast.rhs(NodeId(node)));
      } else {
        const uint32_t pair = ast.rhs(NodeId(node));
        s.b = compile(scope, ast.extra[pair]);
        s.c = compile(scope, ast.extra[pair + 1]);
      }
      s.leaves = stmts[s.b].leaves || stmts[s.c].leaves;
      return done();
    }
    case NodeKind::Case: return compileCase(scope, node, flags);
    case NodeKind::For: {
      const std::span<const uint32_t> parts = ast.list(NodeId(node));
      if (parts.size() != 4) return 0;
      const uint32_t init = parts[0], cond = parts[1], step = parts[2], body = parts[3];
      s.kind = Stmt::Loop;
      s.a = compile(scope, init);
      s.b = sim.bindCondition(scope, cond);
      s.d = compile(scope, body);
      s.c = compile(scope, step);
      s.leaves = stmts[s.d].leaves;
      return done();
    }
    case NodeKind::While:
      s.kind = Stmt::Loop;
      s.b = sim.bindCondition(scope, ast.lhs(NodeId(node)));
      s.d = compile(scope, ast.rhs(NodeId(node)));
      s.leaves = stmts[s.d].leaves;
      return done();
    case NodeKind::Repeat: {
      s.kind = Stmt::Repeat;
      const uint32_t count = sim.bindSelf(scope, ast.lhs(NodeId(node)), false);
      s.a = sim.exprs[count].isReal() ? count : sim.finish(count);
      s.b = compile(scope, ast.rhs(NodeId(node)));
      s.leaves = stmts[s.b].leaves;
      return done();
    }
    case NodeKind::Forever:
      s.kind = Stmt::Forever;
      s.b = compile(scope, ast.lhs(NodeId(node)));
      s.leaves = stmts[s.b].leaves;
      return done();
    case NodeKind::DelayStmt: return unsupported(scope, node, "a delay (`#`) before a statement");
    case NodeKind::EventStmt: return unsupported(scope, node, "an event control (`@`) inside a process");
    case NodeKind::Wait: return unsupported(scope, node, "a `wait` statement");
    case NodeKind::EventTrigger: return unsupported(scope, node, "an event trigger (`->`)");
    case NodeKind::ProcAssign:
      return unsupported(scope, node, "a procedural continuous assignment (`assign` in a process)");
    case NodeKind::Deassign: return unsupported(scope, node, "`deassign`");
    case NodeKind::Force: return unsupported(scope, node, "`force`");
    case NodeKind::Release: return unsupported(scope, node, "`release`");
    case NodeKind::Assign:
    case NodeKind::NonBlockingAssign: {
      s.kind = Stmt::Assign;
      s.flags = sim.kind(node) == NodeKind::NonBlockingAssign ? 1 : 0;
      uint32_t rhs = ast.rhs(NodeId(node));
      if (sim.kind(rhs) == NodeKind::IntraAssign) {
        if (sim.kind(ast.lhs(NodeId(rhs))) != NodeKind::Delay)
          return unsupported(scope, node, "an event control inside an assignment");
        ignored(rhs, "the delay of an assignment in a process");
        rhs = ast.rhs(NodeId(rhs));
      }
      s.a = sim.bindLval(scope, ast.lhs(NodeId(node)), false, true);
      if (sim.lvals[s.a].isReal) return unsupported(scope, node, "an assignment to a real variable");
      s.b = sim.bindAssignRhs(scope, rhs, sim.lvals[s.a].width, false);
      return done();
    }
    case NodeKind::Disable: {
      elab::Entity e = sim.lookupHier(scope, ast.lhs(NodeId(node)), nullptr, false);
      if (e.kind == elab::Entity::Task) e = elab::Entity{elab::Entity::Scope, sim.routines[e.id].scope};
      if (e.kind != elab::Entity::Scope) return 0;
      s.kind = Stmt::Disable;
      s.a = e.id;
      s.leaves = true;
      return done();
    }
    case NodeKind::TaskEnable: return compileCall(scope, node);
    default: return unsupported(scope, node, "this statement");
  }
}

uint32_t ModuleGen::compileCase(uint32_t scope, uint32_t node, uint8_t flags) {
  const std::vector<uint32_t> items(sim.ast.list(NodeId(node)).begin(), sim.ast.list(NodeId(node)).end());
  if (items.empty()) return 0;
  const TK kw = sim.tokKind(sim.ast.mainToken(NodeId(node)));
  Stmt s;
  s.kind = Stmt::Case;
  s.node = node, s.scope = scope;
  s.flags = static_cast<uint8_t>(flags | (kw == TK::KwCasez ? 1 : kw == TK::KwCasex ? 2 : 0));
  // 9.5: every expression is sized to the widest, and signed only when all of them are.
  std::vector<uint32_t> all{sim.bindSelf(scope, items[0], false)}, body{0};
  for (size_t i = 1; i < items.size(); ++i) {
    if (sim.kind(items[i]) == NodeKind::CaseDefault) {
      s.c = compile(scope, sim.ast.lhs(NodeId(items[i])));
      s.d = 1;
      s.leaves = s.leaves || stmts[s.c].leaves;
      continue;
    }
    if (sim.kind(items[i]) != NodeKind::CaseItem) continue;
    const std::vector<uint32_t> parts(sim.ast.list(NodeId(items[i])).begin(), sim.ast.list(NodeId(items[i])).end());
    ++body[0];
    body.push_back(static_cast<uint32_t>(parts.size() - 1));
    for (size_t k = 0; k + 1 < parts.size(); ++k) {
      body.push_back(static_cast<uint32_t>(all.size()));
      all.push_back(sim.bindSelf(scope, parts[k], false));
    }
    body.push_back(compile(scope, parts.back()));
    s.leaves = s.leaves || stmts[body.back()].leaves;
  }
  bool real = false, sgn = true;
  uint32_t width = 1;
  for (uint32_t e : all) {
    real = real || sim.exprs[e].isReal();
    sgn = sgn && sim.exprs[e].isSigned();
    width = std::max(width, sim.exprs[e].width);
  }
  if (real) return unsupported(scope, node, "a `case` on real numbers");
  for (uint32_t& e : all) e = sim.fixWidth(e, width, sgn);
  for (size_t at = 1; at < body.size();) {
    const uint32_t n = body[at++];
    for (uint32_t k = 0; k < n; ++k, ++at) body[at] = all[body[at]];
    ++at;
  }
  s.a = all[0];
  s.b = static_cast<uint32_t>(list.size());
  list.insert(list.end(), body.begin(), body.end());
  stmts.push_back(s);
  return static_cast<uint32_t>(stmts.size() - 1);
}

uint32_t ModuleGen::compileCall(uint32_t scope, uint32_t node) {
  const uint32_t call = sim.ast.lhs(NodeId(node));
  std::vector<uint32_t> args(sim.ast.list(NodeId(call)).begin(), sim.ast.list(NodeId(call)).end());
  const uint32_t nameTok = sim.ast.mainToken(NodeId(call));
  Stmt s;
  s.node = node, s.scope = scope;
  if (sim.kind(call) == NodeKind::Call && sim.tokKind(nameTok) == TK::SystemIdentifier) {
    const std::string name(sim.tokText(nameTok));
    if (name == "$readmemb" || name == "$readmemh" || name == "$sreadmemb" || name == "$sreadmemh") {
      const bool saved = sim.sysTaskArgs;
      sim.sysTaskArgs = true;
      std::vector<uint32_t> bound{static_cast<uint32_t>(args.size())};
      for (uint32_t a : args) {
        const uint32_t x = sim.bindSelf(scope, a, false);
        bound.push_back(sim.exprs[x].isReal() || sim.exprs[x].op == EOp::Empty ? x : sim.finish(x));
      }
      sim.sysTaskArgs = saved;
      s.kind = Stmt::Readmem;
      s.a = name.back() == 'h';
      s.c = name[1] == 's';
      s.b = static_cast<uint32_t>(list.size());
      list.insert(list.end(), bound.begin(), bound.end());
      stmts.push_back(s);
      return static_cast<uint32_t>(stmts.size() - 1);
    }
    // What only prints, dumps or ends a run is not part of the circuit; what computes is refused.
    for (std::string_view computes : {"$swrite", "$sformat", "$q_", "$async$", "$sync$", "$deposit", "$reset", "$save",
                                      "$incsave", "$restart", "$getpattern"})
      if (name.starts_with(computes)) return unsupported(scope, node, "the system task `" + name + "`");
    if (elab::sysTaskId(name) == kNone32)
      return unsupported(scope, node, "the system function `" + name + "` called as a task");
    ignored(node, "`" + name + "`");
    return 0;
  }
  elab::Entity ent;
  if (sim.kind(call) == NodeKind::HierCall) {
    if (args.empty()) return 0;
    ent = sim.lookupHier(scope, args[0], nullptr, false);
    args.erase(args.begin());
  } else {
    ent = sim.lookupLexical(scope, sim.tokSym(nameTok), nullptr);
  }
  if (ent.kind != elab::Entity::Task) return 0;  // reported by the elaboration
  const elab::Routine r = sim.routines[ent.id];
  std::vector<uint32_t> ins{0}, outs{0};
  for (size_t i = 0; i < args.size() && i < r.ports.size(); ++i) {
    if (decl(r.ports[i]).kind == ObjKind::Real) return unsupported(scope, node, "a task with a real argument");
    if (r.portDirs[i] == PortDir::Input || r.portDirs[i] == PortDir::Inout)
      ins.push_back(r.ports[i]), ins.push_back(sim.bindAssignRhs(scope, args[i], decl(r.ports[i]).width, false)),
          ++ins[0];
    if (r.portDirs[i] == PortDir::Output || r.portDirs[i] == PortDir::Inout)
      outs.push_back(r.ports[i]), outs.push_back(sim.bindLval(scope, args[i], false, true)), ++outs[0];
  }
  s.kind = Stmt::Call;
  s.a = ent.id;
  s.b = static_cast<uint32_t>(list.size());
  s.leaves = true;
  list.insert(list.end(), ins.begin(), ins.end());
  list.insert(list.end(), outs.begin(), outs.end());
  stmts.push_back(s);
  return static_cast<uint32_t>(stmts.size() - 1);
}

uint32_t ModuleGen::routine(uint32_t id) {
  if (auto it = routineBody.find(id); it != routineBody.end()) return it->second;
  routineBody[id] = 0;
  const std::span<const uint32_t> children = sim.ast.list(NodeId(sim.routines[id].node));
  const uint32_t body = children.empty() ? 0 : compile(sim.routines[id].scope, children.back());
  return routineBody[id] = body;
}

// The variables of the module a statement assigns, by `=` and by `<=`.
void ModuleGen::assignedIn(uint32_t id, std::unordered_set<uint32_t>& blocking, std::unordered_set<uint32_t>& later,
                           std::unordered_set<uint32_t>& seen) {
  if (id == 0) return;
  const Stmt s = stmts[id];
  auto target = [&](auto&& self, uint32_t l, std::unordered_set<uint32_t>& to) -> void {
    const dig::LVal& v = sim.lvals[l];
    if (v.op == dig::LOp::Concat)
      for (uint32_t i = 0; i < sim.extra[v.a]; ++i) self(self, sim.extra[v.a + 1 + i], to);
    else if (v.obj != kNone32)
      to.insert(v.obj);
  };
  switch (s.kind) {
    case Stmt::Block:
      for (uint32_t i = 0; i < list[s.a]; ++i) assignedIn(list[s.a + 1 + i], blocking, later, seen);
      break;
    case Stmt::If:
      assignedIn(s.b, blocking, later, seen);
      assignedIn(s.c, blocking, later, seen);
      break;
    case Stmt::Case: {
      uint32_t at = s.b + 1;
      for (uint32_t i = 0; i < list[s.b]; ++i) {
        at += list[at] + 1;
        assignedIn(list[at++], blocking, later, seen);
      }
      assignedIn(s.c, blocking, later, seen);
      break;
    }
    case Stmt::Loop:
      assignedIn(s.a, blocking, later, seen);
      assignedIn(s.c, blocking, later, seen);
      assignedIn(s.d, blocking, later, seen);
      break;
    case Stmt::Repeat:
    case Stmt::Forever: assignedIn(s.b, blocking, later, seen); break;
    case Stmt::Assign: target(target, s.a, s.flags & 1 ? later : blocking); break;
    case Stmt::Call: {
      uint32_t at = s.b + 1 + 2 * list[s.b];
      for (uint32_t i = 0; i < list[at]; ++i) target(target, list[at + 2 + 2 * i], blocking);
      if (seen.insert(s.a).second) assignedIn(routine(s.a), blocking, later, seen);
      break;
    }
    default: break;
  }
}

// ---- the state --------------------------------------------------------------------------------
Sig ModuleGen::base(uint32_t key) {
  const uint32_t declared = static_cast<uint32_t>(sim.objects.size()) * 2;
  if (key >= declared) {
    const MemWrite& w = memWrites[(key - declared) / 3];
    const uint32_t which = (key - declared) % 3;
    if (which == 0) return net.filled(decl(w.obj).width, '0');
    return net.filled(which == 1 ? 1 : decl(w.obj).width, 'x');
  }
  const uint32_t obj = key / 2;
  if (!isLocal(obj) && mode == Mode::Initial) {
    auto it = initVal.find(obj);
    if (it != initVal.end()) return net.constant(it->second);
    return net.filled(totalWidth(obj), 'x');
  }
  if ((key & 1) && mixed.count(obj)) {
    auto [it, fresh] = pendingWire.emplace(obj, 0);
    if (fresh) it->second = net.addWire(totalWidth(obj));
    return net.whole(it->second);
  }
  return home(obj);
}

ModuleGen::Delta ModuleGen::collect(size_t mark, bool restore) {
  Delta d;
  ++stamp;
  for (size_t i = mark; i < log.size(); ++i) {
    const uint32_t k = log[i].key;
    if (stampOf[k] == stamp) continue;
    stampOf[k] = stamp;
    d.emplace_back(k, cur[k]);
  }
  if (restore) {
    for (size_t i = log.size(); i-- > mark;) cur[log[i].key] = log[i].old;
    log.resize(mark);
  }
  return d;
}

// The state after two ways, taken when `cond` is 0 and 1. A key without a value has the one
// it had before.
ModuleGen::Delta ModuleGen::merge(Sig cond, const Delta& zero, const Delta& one) {
  Delta out;
  out.reserve(zero.size() + one.size());
  ++stamp;
  for (const auto& [k, v] : zero) {
    stampOf[k] = stamp;
    slotOf[k] = static_cast<uint32_t>(out.size());
    out.emplace_back(k, v);
  }
  const size_t first = out.size();
  std::vector<uint8_t> both(first, 0);
  auto value = [&](uint32_t k, Sig v) {
    return v.width ? v : base(k);
  };
  auto choose = [&](Sig a, Sig b) {
    if (a.width != b.width) {  // the address of a memory write one way does not make
      const uint32_t w = std::max(a.width, b.width);
      a = net.isFilled(a, 'x') ? net.filled(w, 'x') : net.extend(a, w, false);
      b = net.isFilled(b, 'x') ? net.filled(w, 'x') : net.extend(b, w, false);
    }
    return net.mux(cond, a, b);
  };
  for (const auto& [k, v] : one) {
    if (stampOf[k] == stamp && slotOf[k] < first) {
      both[slotOf[k]] = 1;
      Sig& z = out[slotOf[k]].second;
      if (!z.width && !v.width) continue;
      z = choose(value(k, z), value(k, v));
    } else {
      out.emplace_back(k, choose(get(k), value(k, v)));
    }
  }
  for (size_t i = 0; i < first; ++i)
    if (!both[i]) out[i].second = choose(value(out[i].first, out[i].second), get(out[i].first));
  return out;
}

void ModuleGen::resetState() {
  for (const Undo& u : log) cur[u.key] = Sig{};
  log.clear();
  cur.resize(sim.objects.size() * 2);
  memWrites.clear();
  targets.clear();
  path.clear();
  mixed.clear();
  pendingWire.clear();
  outsideReads.clear();
  hiddenReads.clear();
  live = true;
  callDepth = 0;
}

// What `obj` holds when the process is done: its last `<=` over its last `=`.
Sig ModuleGen::finalValue(uint32_t obj) {
  const Sig now = cur[obj * 2], later = cur[obj * 2 + 1];
  if (!later.width) return now;
  auto it = pendingWire.find(obj);
  if (it == pendingWire.end()) return later;
  const Sig before = now.width ? now : base(obj * 2);
  std::vector<Sig> out;
  for (const Net::Part& p : net.parts(later, Net::Hole{Net::Hole::Home, it->second, 1, later.width}))
    out.push_back(net.mux(p.en, net.slice(before, p.lo, p.width), p.d));
  return net.concat(out);
}

std::vector<uint32_t> ModuleGen::changedObjects() {
  std::vector<uint32_t> out;
  ++stamp;
  for (const Undo& u : log) {
    if (u.key >= sim.objects.size() * 2 || isLocal(u.key / 2) || stampOf[u.key & ~1u] == stamp) continue;
    stampOf[u.key & ~1u] = stamp;
    if (cur[u.key & ~1u].width || cur[u.key | 1].width) out.push_back(u.key / 2);
  }
  std::sort(out.begin(), out.end());
  return out;
}

void ModuleGen::leave(size_t target, Sig extra) {
  const Target& t = targets[target];
  Sig cond = net.bit(true);  // from the outermost condition in: the exits of a loop share what they have in common
  for (size_t i = t.path; i < path.size(); ++i) cond = net.andBit(cond, path[i]);
  cond = net.andBit(cond, extra);
  targets[target].exits.push_back(Exit{cond, collect(t.mark, false)});
}

void ModuleGen::finishTarget() {
  Target t = std::move(targets.back());
  targets.pop_back();
  path.resize(t.path);
  if (t.exits.empty()) return;
  Delta d = collect(t.mark, true);
  if (!live) {  // the last way out is what is left
    d = std::move(t.exits.back().delta);
    t.exits.pop_back();
  }
  for (size_t i = t.exits.size(); i-- > 0;)
    d = merge(t.exits[i].cond, d, t.exits[i].delta);  // the first one taken wins
  apply(d);
  live = true;
}

// ---- executing --------------------------------------------------------------------------------
void ModuleGen::exec(uint32_t id) {
  if (id == 0 || !live || restart) return;
  const Stmt s = stmts[id];
  net.node = s.node;
  switch (s.kind) {
    case Stmt::Nop: break;
    case Stmt::Block:
      if (s.b != kNone32) enter(s.b);
      for (uint32_t i = 0; i < list[s.a]; ++i) exec(list[s.a + 1 + i]);
      if (s.b != kNone32) finishTarget();
      break;
    case Stmt::If: {
      const Sig c = condition(s.a);
      if (net.isConst(c)) {
        exec(net.bitAt(c, 0) == '1' ? s.b : s.c);
        break;
      }
      const size_t mark = log.size();
      if (s.leaves) path.push_back(c);
      exec(s.b);
      Delta one = collect(mark, true);
      const bool liveOne = live;
      live = true;
      if (s.leaves) path.back() = net.bitNot(c);
      exec(s.c);
      Delta zero = collect(mark, true);
      if (s.leaves) path.pop_back();
      net.node = s.node;
      if (live && liveOne)
        apply(merge(c, zero, one));
      else if (live || liveOne)
        apply(live ? zero : one);
      live = live || liveOne;
      break;
    }
    case Stmt::Case: execCase(s); break;
    case Stmt::Loop:
    case Stmt::Repeat:
    case Stmt::Forever: execLoop(s); break;
    case Stmt::Assign: {
      const uint32_t w = sim.lvals[s.a].width;
      const Sig v = net.slice(ev(s.b), 0, w);
      if (live) assign(s.a, v, s.flags & 1, s.node);
      break;
    }
    case Stmt::Call: {
      std::vector<uint32_t> ins, outPorts, targetsOf;
      std::vector<Sig> args, outs;
      uint32_t at = s.b;
      const uint32_t n = list[at++];
      for (uint32_t i = 0; i < n; ++i, at += 2) {
        ins.push_back(list[at]);
        args.push_back(net.slice(ev(list[at + 1]), 0, decl(list[at]).width));
      }
      const uint32_t m = list[at++];
      for (uint32_t i = 0; i < m; ++i, at += 2) outPorts.push_back(list[at]), targetsOf.push_back(list[at + 1]);
      callBody(s.a, ins, args, outs, outPorts);
      for (uint32_t i = 0; i < outs.size() && live; ++i) {
        const uint32_t w = sim.lvals[targetsOf[i]].width;
        assign(targetsOf[i], net.extend(outs[i], w, decl(outPorts[i]).isSigned), false, s.node);
      }
      break;
    }
    case Stmt::Disable: {
      for (size_t t = targets.size(); t-- > 0;)
        if (targets[t].scope == s.a) {
          leave(t, net.bit(true));
          live = false;
          return;
        }
      refuse(s.node, "a `disable` of a block that this statement is not inside of");
      live = false;
      break;
    }
    case Stmt::Readmem: readmem(s); break;
    case Stmt::Unsupported:
      refuse(s.node, texts[s.a]);
      live = false;
      break;
  }
}

void ModuleGen::callBody(uint32_t r, std::span<const uint32_t> ins, const std::vector<Sig>& args,
                         std::vector<Sig>& outs, std::span<const uint32_t> outPorts) {
  const uint32_t node = net.node;
  if (++callDepth > kMaxCallDepth || stackNearlyGone()) {
    refuse(sim.routines[r].node, "`" + std::string(sim.symText(sim.routines[r].name)) +
                                     "`, which calls itself without an end that is known at compile time,");
    live = false;
    --callDepth;
    return;
  }
  const uint32_t body = routine(r);
  const std::vector<uint32_t>& locals = D.routineObjects[r];
  std::vector<Sig> saved;
  for (uint32_t o : locals) {
    saved.push_back(cur[o * 2]);
    if (cur[o * 2].width) set(o * 2, Sig{});
  }
  for (size_t i = 0; i < ins.size(); ++i) set(ins[i] * 2, args[i]);
  enter(sim.routines[r].scope);
  exec(body);
  finishTarget();
  for (uint32_t p : outPorts) outs.push_back(decl(p).kind == ObjKind::Real ? net.filled(64, 'x') : get(p * 2));
  for (uint32_t p : outPorts)
    if (decl(p).kind == ObjKind::Real) refuse(sim.routines[r].node, "a function or task with a real result");
  for (size_t i = 0; i < locals.size(); ++i)
    if (cur[locals[i] * 2].width || saved[i].width) set(locals[i] * 2, saved[i]);
  net.node = node;
  --callDepth;
}

// Loops are unrolled. A condition that is a signal guards what follows it: the loop is left
// there in one case and goes on in the other, until the condition is known to be false.
void ModuleGen::execLoop(const Stmt& s) {
  if (s.kind == Stmt::Loop) exec(s.a);
  if (!live) return;
  Sig count;
  bool countSigned = false;
  if (s.kind == Stmt::Repeat) {
    count = ev(s.a);
    countSigned = sim.exprs[s.a].isSigned();
    if (net.hasUnknown(count)) return;  // no iteration (9.6)
  }
  enter(kLoopScope);
  const size_t me = targets.size() - 1;
  uint32_t guarded = 0;
  for (uint32_t i = 0; live && !restart && !failed; ++i) {
    net.node = s.node;
    Sig c = net.bit(true);
    if (s.kind == Stmt::Loop) {
      c = condition(s.b);
    } else if (s.kind == Stmt::Repeat) {
      const uint32_t w = std::max(count.width, 32u) + 1;
      c = net.compare(Op::Gt, net.extend(count, w, countSigned), net.number(w, i), true);
    }
    if (net.isConst(c)) {
      if (net.bitAt(c, 0) != '1') break;
    } else {
      leave(me, net.bitNot(c));
      path.push_back(c);
      ++guarded;
    }
    if (i >= kMaxIterations || guarded > kMaxGuarded) {
      refuse(s.node, "a loop whose end is not known at compile time",
             "its condition stays true or a signal for " + std::to_string(i) + " iterations");
      live = false;
      break;
    }
    exec(s.kind == Stmt::Loop ? s.d : s.b);
    if (s.kind == Stmt::Loop && live) exec(s.c);
  }
  finishTarget();
}

// ---- case -------------------------------------------------------------------------------------
Sig ModuleGen::matches(Sig sel, Sig item, uint8_t kind, uint32_t node) {
  const char* what = kind == 0 ? "case" : kind == 1 ? "casez" : "casex";
  auto free = [&](char b) {
    return (kind >= 1 && b == 'z') || (kind == 2 && b == 'x');
  };
  if (!net.hasUnknown(item) && !(net.isConst(sel) && net.hasUnknown(sel))) return net.compare(Op::Eq, sel, item, false);
  std::vector<Sig> a, b;
  for (uint32_t i = 0; i < sel.width;) {
    const char x = net.bitAt(sel, i), y = net.bitAt(item, i);
    if (free(x) || free(y)) {
      ++i;
      continue;
    }
    if (x > '1' || y > '1') {
      if (x && y && x == y) {  // both constant and the same unknown
        ++i;
        continue;
      }
      if (y > '1')
        mismatch(node, std::string("an x or z in an item of `") + what +
                           "`: a signal of the netlist is 0 or 1, so the item never matches there");
      return net.bit(false);
    }
    uint32_t w = 1;
    while (i + w < sel.width && net.bitAt(sel, i + w) <= '1' && net.bitAt(item, i + w) <= '1') ++w;
    a.push_back(net.slice(sel, i, w)), b.push_back(net.slice(item, i, w));
    i += w;
  }
  if (a.empty()) return net.bit(true);
  return net.compare(Op::Eq, net.concat(a), net.concat(b), false);
}

namespace {
// Item patterns (casePattern): whether no value matches two of them. They differ, so without a
// bit that does not matter none does.
bool excludeEachOther(const std::vector<std::string>& ps) {
  auto overlap = [](const std::string& a, const std::string& b) {
    for (size_t i = 0; i < a.size(); ++i)
      if (a[i] != '-' && b[i] != '-' && a[i] != b[i]) return false;
    return true;
  };
  if (std::ranges::none_of(ps, [](const std::string& p) { return p.contains('-'); })) return true;
  if (ps.size() > 512) return false;  // every pair is looked at
  for (size_t i = 0; i < ps.size(); ++i)
    for (size_t k = i + 1; k < ps.size(); ++k)
      if (overlap(ps[i], ps[k])) return false;
  return true;
}
// Whether every value matches one of the patterns, by cutting the space at a bit that some
// pattern looks at. `budget` bounds the work; running out of it is "not known to".
bool covers(std::vector<const std::string*> ps, size_t bit, int& budget) {
  if (--budget < 0) return false;
  for (; !ps.empty(); ++bit) {
    if (bit == ps[0]->size()) return true;
    bool looks = false;
    for (const std::string* p : ps) looks = looks || (*p)[bit] != '-';
    if (!looks) continue;
    std::vector<const std::string*> zero, one;
    for (const std::string* p : ps) {
      if ((*p)[bit] != '1') zero.push_back(p);
      if ((*p)[bit] != '0') one.push_back(p);
    }
    return covers(std::move(zero), bit + 1, budget) && covers(std::move(one), bit + 1, budget);
  }
  return false;
}
}  // namespace

// Which values of the selector's signals choose which item, where every item is a list of values.
void ModuleGen::tableValues(CaseItems& out, Sig sel, std::span<const uint32_t> itemOf,
                            std::span<const std::string> patterns) {
  std::vector<Sig> bits;
  std::vector<uint32_t> at;
  for (uint32_t b = 0; b < sel.width; ++b)
    if (net.bitAt(sel, b) == 0) bits.push_back(net.slice(sel, b, 1)), at.push_back(b);
  std::vector<std::vector<uint32_t>> values(out.items.size());
  for (size_t i = 0; i < patterns.size(); ++i) {
    uint32_t v = 0;
    for (size_t b = 0; b < at.size(); ++b) {
      const char c = patterns[i][at[b]];
      if (c == '-' || (c == '1' && b >= 20)) return;
      if (c == '1') v |= 1u << b;
    }
    values[itemOf[i]].push_back(v);
  }
  out.address = net.concat(bits), out.values = std::move(values);
}

// The items that can match, with what is known of all of them.
ModuleGen::CaseItems ModuleGen::caseItems(const Stmt& s) {
  const uint8_t kind = s.flags & 3;
  const Sig sel = ev(s.a);
  CaseItems out;
  std::vector<std::string> patterns;  // of the items, while they are all constant
  std::vector<uint32_t> patternItem;  // whose they are
  std::unordered_set<std::string> seen;
  bool constant = !net.isConst(sel);
  uint32_t at = s.b + 1;
  for (uint32_t i = 0; i < list[s.b] && !out.always; ++i) {
    const uint32_t n = list[at++];
    Sig match = net.bit(false);
    for (uint32_t k = 0; k < n; ++k, ++at) {
      const Sig item = ev(list[at]);
      constant = constant && net.isConst(item);
      if (constant) {
        std::string p = casePattern(sel, item, kind);
        if (!p.empty()) {
          if (!seen.insert(p).second) continue;  // an earlier item has it
          patterns.push_back(std::move(p));
          patternItem.push_back(static_cast<uint32_t>(out.items.size()));
        }
      }
      match = net.orBit(match, matches(sel, item, kind, sim.exprs[list[at]].node));
    }
    const uint32_t stmt = list[at++];
    if (net.isFilled(match, '0')) continue;
    out.always = net.isFilled(match, '1');
    out.items.push_back({match, stmt});
  }
  out.exclusive = s.flags & 8;
  if (constant && !out.always && patterns.size() >= kTableValues) tableValues(out, sel, patternItem, patterns);
  if (constant && !out.always) {
    std::vector<const std::string*> all;
    for (const std::string& p : patterns) all.push_back(&p);
    int budget = 1 << 16;
    out.exclusive = out.exclusive || excludeEachOther(patterns);
    out.full = !all.empty() && covers(std::move(all), 0, budget);
  }
  return out;
}

// Per bit of a constant item 0, 1 or - (does not matter); empty: it never matches.
std::string ModuleGen::casePattern(Sig sel, Sig item, uint8_t kind) const {
  std::string p(item.width, '-');
  for (uint32_t b = 0; b < item.width; ++b) {
    const char v = net.bitAt(item, b), known = net.bitAt(sel, b);
    if (known == '0' || known == '1') {  // a bit of the selector that is only an extension
      if (v <= '1' && v != known) return {};
    } else if (v <= '1') {
      p[b] = v;
    } else if (!((kind >= 1 && v == 'z') || kind == 2)) {
      return {};
    }
  }
  return p;
}

ModuleGen::Way ModuleGen::execWay(const Stmt& s, uint32_t stmt, Sig match, Sig taken) {
  const size_t mark = log.size();
  if (s.leaves) path.push_back(taken);
  live = true;
  exec(stmt);
  Way w{match, collect(mark, true), live};
  if (s.leaves) path.pop_back();
  live = true;
  net.node = s.node;
  return w;
}

void ModuleGen::execCase(const Stmt& s) {
  const CaseItems found = caseItems(s);
  const bool fullAttribute = s.flags & 4;
  if (found.items.empty()) {
    if (s.d || !fullAttribute) exec(s.c);
    return;
  }
  if (found.always && found.items.size() == 1) return exec(found.items[0].stmt);

  std::vector<Way> ways;
  Sig none = net.bit(true);  // no item so far matched
  for (const CaseItems::Item& f : found.items) {
    ways.push_back(execWay(s, f.stmt, f.match, s.leaves && !found.exclusive ? net.andBit(f.match, none) : f.match));
    if (s.leaves) none = net.andBit(none, net.bitNot(f.match));
  }
  // The way that is taken when nothing matches.
  Way rest;
  bool never = false;
  if (found.always || found.full) {
    rest = std::move(ways.back());
    ways.pop_back();
  } else if (s.d) {
    rest = execWay(s, s.c, none, none);
  } else {
    never = fullAttribute;
  }
  live = (rest.live && !never) || std::ranges::any_of(ways, &Way::live);
  if (live) mergeWays(ways, rest, never || !rest.live, found);
}

// What a `case` chooses where every choice is a constant: a word of a memory that nothing writes, as Yosys'
// proc_rom makes them. Width 0: not a table, or one too small or too empty to be worth it.
Sig ModuleGen::table(const CaseItems& found, std::span<const Net::Arm> arms, Sig other) {
  const auto word01x = [&](Sig v) {
    return net.isConst(v) && !net.mayZ(v);
  };
  if (!found.address.width || !word01x(other) ||
      !std::ranges::all_of(arms, [&](const Net::Arm& a) { return word01x(a.val); }))
    return {};
  uint32_t last = 0;
  size_t count = 0;
  for (const std::vector<uint32_t>& vs : found.values)
    for (uint32_t v : vs) last = std::max(last, v), ++count;
  const uint32_t digits = std::max(1u, static_cast<uint32_t>(std::bit_width(last)));
  if ((size_t(1) << digits) > 4 * count) return {};
  std::vector<Sig> words(size_t(1) << digits, other);
  for (size_t i = 0; i < arms.size(); ++i)
    for (uint32_t v : found.values[i]) words[v] = arms[i].val;
  const LogicVec all = net.value(net.concat(words));
  Rom rom{other.width, net.node, std::string(all.width(), '0')};
  for (uint32_t b = 0; b < all.width(); ++b) rom.words[b] = bitChar(all.bit(b));
  const auto [at, fresh] = romOf.emplace(std::to_string(rom.width) + ':' + rom.words, roms.size());
  if (fresh) roms.push_back(std::move(rom));
  const uint32_t more = found.address.width - digits;
  const Sig word = net.memrd(kRom + at->second, net.slice(found.address, 0, digits), other.width);
  if (!more) return word;
  return net.mux(net.reduce(Op::ReduceOr, net.slice(found.address, digits, more)), word, other);
}

// One multiplexer per variable that some way assigns. `restNever`: no value comes from `rest`.
void ModuleGen::mergeWays(const std::vector<Way>& ways, const Way& rest, bool restNever, const CaseItems& found) {
  const bool exclusive = found.exclusive;
  std::vector<uint32_t> keys;
  std::vector<std::vector<std::pair<uint32_t, Sig>>> of;  // per key: (way, value)
  ++stamp;
  auto collectFrom = [&](const Way& way, uint32_t number) {
    if (!way.live) return;
    for (const auto& [k, v] : way.delta) {
      if (stampOf[k] != stamp) {
        stampOf[k] = stamp;
        slotOf[k] = static_cast<uint32_t>(keys.size());
        keys.push_back(k);
        of.emplace_back();
      }
      of[slotOf[k]].emplace_back(number, v);
    }
  };
  const uint32_t restWay = static_cast<uint32_t>(ways.size());
  for (uint32_t w = 0; w < restWay; ++w) collectFrom(ways[w], w);
  collectFrom(rest, restWay);
  Delta out;
  std::vector<Net::Arm> arms;
  for (size_t i = 0; i < keys.size(); ++i) {
    const uint32_t k = keys[i];
    const Sig before = get(k);
    uint32_t width = before.width;
    for (const auto& [w, v] : of[i]) width = std::max(width, v.width);
    auto fit = [&](Sig v) {
      if (!v.width) v = base(k);
      return v.width == width ? v : net.isFilled(v, 'x') ? net.filled(width, 'x') : net.extend(v, width, false);
    };
    Sig other = before;
    bool keeps = true;  // `other` is what the variable had
    if (of[i].back().first == restWay) {
      other = of[i].back().second;
      of[i].pop_back();
      keeps = false;
    }
    if (restNever) {
      other = net.filled(width, 'x');
      keeps = false;
    }
    other = fit(other);
    arms.clear();
    size_t next = 0;
    for (uint32_t w = 0; w < restWay; ++w) {
      const bool assigns = next < of[i].size() && of[i][next].first == w;
      const Sig v = assigns ? of[i][next++].second : before;
      if (ways[w].live && (assigns || !exclusive || !keeps)) arms.push_back({ways[w].match, fit(v)});
    }
    Sig r = other;
    if (const Sig word = arms.size() == restWay ? table(found, arms, other) : Sig{}; word.width)
      r = word;
    else if (exclusive)
      r = net.pmux(arms, other);
    else
      for (size_t a = arms.size(); a-- > 0;) r = net.mux(arms[a].sel, r, arms[a].val);
    out.emplace_back(k, r);
  }
  apply(out);
}

// ---- $readmemb, $readmemh (17.2.8), read when the netlist is made -----------------------------
void ModuleGen::readmem(const Stmt& s) {
  const uint32_t n = list[s.b];
  auto arg = [&](uint32_t i) {
    return list[s.b + 1 + (s.c ? i == 0 ? 3 : i - 1 : i)];
  };
  auto present = [&](uint32_t i) {
    return i < n && sim.exprs[arg(i)].op != EOp::Empty;
  };
  if (mode != Mode::Initial) {
    refuse(s.node, "`$readmem` outside an initial block");
    live = false;
    return;
  }
  if (n < 2 || sim.exprs[arg(1)].op != EOp::Read || decl(sim.exprs[arg(1)].a).dims.size() != 1)
    return refuse(s.node, "this `$readmem`", "it takes a file name and a memory of one dimension");
  const uint32_t obj = sim.exprs[arg(1)].a;
  if (!usable(obj, s.node)) return;
  const Decl o = decl(obj);
  const Dim d = o.dims[0];
  const int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
  int64_t range[2] = {lo, hi};
  for (uint32_t i = 0; i < 2; ++i)
    if (present(2 + i)) {
      const Sig v = ev(arg(2 + i));
      if (!net.toInt(v, sim.exprs[arg(2 + i)].isSigned(), range[i]))
        return refuse(s.node, "an address of `$readmem` that is not a constant");
    }
  if (present(2) && !present(3)) range[1] = range[0] <= hi ? hi : lo;
  const int64_t start = std::clamp(range[0], lo, hi), finish = std::clamp(range[1], lo, hi);
  std::string text, name;
  auto textOf = [&](uint32_t e) {
    const Sig v = ev(e);
    return net.isConst(v) ? lv::toChars(net.value(v)) : std::string();
  };
  if (s.c) {
    for (uint32_t i = 3; i < n; ++i) text += textOf(list[s.b + 1 + i]) + "\n";
  } else {
    name = textOf(arg(0));
    std::ifstream file(sim.fio.resolve(name, true), std::ios::binary);
    if (!file) return refuse(s.node, "`$readmem` of `" + name + "`", "the file cannot be opened");
    std::stringstream ss;
    ss << file.rdbuf();
    text = ss.str();
  }
  std::vector<sim::ReadmemItem> items;
  if (std::string why = sim::parseReadmem(text, s.a != 0, o.width, items); !why.empty())
    return refuse(s.node, "`$readmem` of `" + name + "`", why);
  const bool memory = ob(obj).memory;
  std::string* words = nullptr;
  LogicVec all;
  if (memory) {
    words = &memInit[obj];
    if (words->empty()) words->assign(size_t(o.width) * o.count, 'x');
  } else {
    all = net.value(cur[obj * 2].width ? cur[obj * 2] : base(obj * 2));
  }
  const int64_t step = start <= finish ? 1 : -1;
  int64_t addr = start;
  bool done = false;
  for (const sim::ReadmemItem& it : items) {
    if (it.isAddress) {
      addr = static_cast<int64_t>(it.address);
      if (step > 0 ? (addr < start || addr > finish) : (addr > start || addr < finish))
        return refuse(s.node, "`$readmem` of `" + name + "`",
                      "address " + std::to_string(addr) + " is outside the range being loaded");
      done = false;
      continue;
    }
    if (done) continue;
    const size_t e = static_cast<size_t>(addr - lo) * o.width;
    for (uint32_t b = 0; b < o.width; ++b) {
      if (memory)
        (*words)[e + b] = "01zx"[static_cast<int>(it.value.bit(b))];
      else
        all.setBit(static_cast<uint32_t>(e + b), it.value.bit(b));
    }
    if (addr == finish)
      done = true;
    else
      addr += step;
  }
  if (!memory) set(obj * 2, net.constant(all));
}

}  // namespace vams::rtlil
