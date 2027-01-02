// What the static schedule reads of a process is written out first (plan.cpp, Planner::rewrite):
//
//   * a call of a function that only computes (10.4) becomes its statements before the statement that
//     calls it, with variables of their own, and a variable for the result; an enabled task without
//     timing controls too. An assignment `assign y = f(a);` with one becomes
//     `always @(a) t = f(a);` and `assign y = t;`: its process is one of Plan::made;
//   * a loop of constant length becomes its turns, with the loop variable's values in place of it.
//
// A function without `automatic` keeps its variables from one call to the next: it is written out only
// if no path reads one before writing it, and nobody else looks at them.
#pragma once
#include <functional>
#include <map>
#include <set>

#include "vams/dig/kernel.h"

namespace vams::dig {

// The operands of an expression that are expressions.
template <class Fn>
void children(const Kernel& k, const Expr& e, Fn&& fn) {
  auto list = [&](uint32_t at) {
    for (uint32_t i = 0; i < k.extra[at]; ++i) fn(k.extra[at + 1 + i]);
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst:
    case EOp::Read:
    case EOp::Scope:
    case EOp::Empty: return;
    case EOp::ReadElem:
    case EOp::Call:
    case EOp::SysCall: return list(e.b);
    case EOp::Concat:
    case EOp::Resolve: return list(e.a);
    case EOp::Repl: return fn(e.b);
    case EOp::PartSel:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor:
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec: return fn(e.a);
    case EOp::Cond: fn(e.a), fn(e.b), fn(e.c); return;
    default: fn(e.a), fn(e.b);
  }
}

struct Rewriter {
  Kernel& k;
  // Whether every path through `code` (as `always @(...) code`) writes each variable before it reads
  // it, and `result` surely.
  std::function<bool(const Code& code, uint32_t result)> closed;

  struct Routine {
    int state = 0;                 // 0 not looked at, 1 being looked at, 2 good, 3 not
    std::vector<uint32_t> locals;  // everything it declares
    bool writesFirst =
        false;  // (automatic) every path writes its variables before it reads them: they need no x to begin with
  };
  std::map<uint32_t, Routine> routines;
  std::vector<std::vector<uint32_t>>
      usersOf;                           // per object of a routine: the codes that name it (kNone32: something else)
  std::map<uint32_t, uint32_t> localOf;  // object -> its routine

  // A value change dump shows the variables of a routine: a call that is written out gives them what the call would
  // have left there (SOp::Show; the kernels pass over it). `when`: the call is one of an operand that is evaluated only
  // while this is 1.
  bool shows = false;
  uint32_t when = kNone32;

  explicit Rewriter(Kernel& kernel) : k(kernel) {}

  // ---- which routines ----
  void eachExpr(const Code& c, const std::function<void(uint32_t)>& expr,
                const std::function<void(uint32_t)>& lval) const {
    for (const Instr& in : c.ins) {
      switch (in.op) {
        case SOp::Assign: expr(in.b), lval(in.a); break;
        case SOp::AssignNB: expr(in.b), lval(in.a); break;
        case SOp::Eval:
        case SOp::JumpIfNot:
        case SOp::RepeatBegin:
        case SOp::Delay:
        case SOp::WaitCond: expr(in.b); break;
        case SOp::AssignTemp:
        case SOp::Trigger:
        case SOp::Deassign:
        case SOp::Release: lval(in.a); break;
        case SOp::ProcAssign:
        case SOp::Force: expr(in.b), lval(in.a); break;
        case SOp::Case:
          expr(in.a);
          for (uint32_t i = 0; i < k.extra[in.b]; i += 2) expr(k.extra[in.b + 1 + i]);
          break;
        case SOp::SysTask:
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) expr(k.extra[in.b + 1 + i]);
          break;
        case SOp::CallTask: {
          const uint32_t n = k.extra[in.b], at = in.b + 1 + 2 * n;
          for (uint32_t i = 0; i < n; ++i) expr(k.extra[in.b + 2 + 2 * i]);
          for (uint32_t i = 0; i < k.extra[at]; ++i) lval(k.extra[at + 2 + 2 * i]);
          break;
        }
        default: break;
      }
    }
  }
  void lvalObjs(uint32_t lval, std::vector<uint32_t>& objs) const {
    const LVal& l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) lvalObjs(k.extra[l.a + 1 + i], objs);
      return;
    }
    if (l.obj != kNone32) objs.push_back(l.obj);
    if (l.index != kNone32)
      for (uint32_t i = 0; i < k.extra[l.index]; ++i) k.collectReads(k.extra[l.index + 1 + i], objs);
    if (l.op == LOp::Bit || l.op == LOp::IdxPart) k.collectReads(l.a, objs);
  }
  void eachTarget(uint32_t lval, const std::function<void(uint32_t)>& fn) const {  // the places it is made of
    const LVal& l = k.lvals[lval];
    if (l.op != LOp::Concat) return fn(lval);
    for (uint32_t i = 0; i < k.extra[l.a]; ++i) eachTarget(k.extra[l.a + 1 + i], fn);
  }
  bool within(uint32_t scope, uint32_t outer) const {
    for (; scope != kNone32; scope = k.scopes[scope].parent)
      if (scope == outer) return true;
    return false;
  }
  // Who names the variables of routines. False: there is no routine.
  bool look() {
    if (k.routines.empty()) return false;
    std::map<uint32_t, uint32_t> byScope;
    for (uint32_t r = 0; r < k.routines.size(); ++r) byScope[k.routines[r].scope] = r;
    for (uint32_t o = 0; o < k.objects.size(); ++o)
      for (uint32_t s = k.objects[o].scope; s != kNone32; s = k.scopes[s].parent)
        if (auto it = byScope.find(s); it != byScope.end()) {
          localOf[o] = it->second;
          routines[it->second].locals.push_back(o);
          break;
        }
    usersOf.assign(k.objects.size(), {});
    auto use = [&](const std::vector<uint32_t>& objs, uint32_t who) {
      for (uint32_t o : objs)
        if (localOf.count(o) && (usersOf[o].empty() || usersOf[o].back() != who)) usersOf[o].push_back(who);
    };
    for (uint32_t c = 0; c < k.codes.size(); ++c) {
      std::vector<uint32_t> objs;
      eachExpr(k.codes[c], [&](uint32_t e) { k.collectReads(e, objs); }, [&](uint32_t l) { lvalObjs(l, objs); });
      use(objs, c);
    }
    for (const ContAssign& a : k.assigns) {
      std::vector<uint32_t> objs;
      k.collectReads(a.expr, objs);
      use(objs, kNone32);
    }
    for (const EventControl& e : k.eventControls)
      for (const std::vector<uint32_t>& ds : e.deps) use(ds, kNone32);
    return true;
  }
  bool plainObject(uint32_t o) const {
    const Object& x = k.objects[o];
    return x.kind == ObjKind::Var && x.var != elab::VarType::String && x.width >= 1 && x.width <= 4096 &&
           x.count == 1 && x.dims.empty();
  }
  bool smallArray(
      uint32_t o) const {  // (every element is a variable of its own to who asks whether it is written first)
    const Object& x = k.objects[o];
    return !shows && x.kind == ObjKind::Var && x.var != elab::VarType::String && x.width >= 1 && x.width <= 4096 &&
           !x.dims.empty() && x.count <= 64;
  }
  const Routine* accept(uint32_t rid, uint32_t node) {
    Routine& r = routines[rid];
    if (r.state) return r.state == 2 ? &r : nullptr;
    r.state = 1;
    const bool good = decide(rid, node, r);
    routines[rid].state = good ? 2 : 3;
    return good ? &routines[rid] : nullptr;
  }
  bool decide(uint32_t rid, uint32_t node, Routine& r) {
    const elab::Routine& x = k.routines[rid];
    if (x.analog || (x.kind == elab::RoutineKind::Function && x.result == kNone32)) return false;
    if (!k.rrt(rid).compiled && (k.rrt(rid).compiling || !k.ensureCompiled(rid, node))) return false;
    const uint32_t code = k.rrt(rid).code;
    const Code c = k.codes[code];
    for (uint32_t o : r.locals) {
      if (!plainObject(o) && !smallArray(o)) return false;
      for (uint32_t who : usersOf[o])
        if (who != code) return false;
    }
    for (const Instr& in : c.ins) switch (in.op) {
        case SOp::Assign:
        case SOp::JumpIfNot:
        case SOp::Case:
        case SOp::RepeatBegin:
        case SOp::RepeatTest:
        case SOp::ScopeEnter:
        case SOp::ScopeLeave:
        case SOp::Return: break;
        case SOp::Disable:
          if (in.a != x.scope && exitOf(c, static_cast<uint32_t>(&in - c.ins.data())) == kNone32) return false;
          break;
        case SOp::Jump:
          if (in.flags & 1) return false;
          break;
        case SOp::AssignNB:
          if (in.c != kNone32 || x.kind == elab::RoutineKind::Function) return false;
          break;
        case SOp::CallTask:
          if (!accept(in.a, in.node)) return false;
          break;
        case SOp::SysTask:
          if (!prints(in) || x.kind == elab::RoutineKind::Function) return false;
          break;
        default: return false;
      }
    bool good = true;
    std::vector<uint32_t> objs;
    eachExpr(
        c, [&](uint32_t e) { good = good && callsGood(e), k.collectReads(e, objs); },
        [&](uint32_t l) { lvalObjs(l, objs); });
    if (!good) return false;
    for (uint32_t o : objs) {
      auto it = localOf.find(o);
      const bool own = it != localOf.end() && it->second == rid;
      if (!own && it != localOf.end()) return false;
    }
    // Its own text as an `always` body: the arguments, then the statements.
    Code all;
    all.ins.emplace_back();
    Instr stop;
    stop.op = SOp::Jump;
    for (uint32_t i = 0; i < x.ports.size(); ++i)
      if (x.portDirs[i] != elab::PortDir::Output)
        all.ins.push_back(assign(x.ports[i], constant(LogicVec(k.objects[x.ports[i]].width, 0)), 0, 0));
    splice(all, c, {});
    all.ins.push_back(stop);
    if (bool some = false; !inlineCalls(all, some) || !expand(all)) return x.automatic;
    if (x.automatic) {
      r.writesFirst = closed(all, kNone32);
      return true;
    }
    std::vector<uint32_t> results;
    if (x.result != kNone32) results.push_back(x.result);
    for (uint32_t i = 0; i < x.ports.size(); ++i)
      if (x.portDirs[i] != elab::PortDir::Input) results.push_back(x.ports[i]);
    for (uint32_t o : results)
      if (!closed(all, o)) return false;
    return closed(all, kNone32);
  }
  bool callsGood(uint32_t id) {  // every call in it can be written out
    const Expr e = k.exprs[id];
    if (e.op == EOp::Call) {
      if (k.routines[e.a].kind != elab::RoutineKind::Function || !accept(e.a, e.node) || e.isReal() ||
          e.width != k.objects[k.routines[e.a].result].width)
        return false;
      if (k.extra[e.b] != k.routines[e.a].ports.size()) return false;
    }
    bool good = true;
    children(e, [&](uint32_t c) { good = good && callsGood(c); });
    return good;
  }
  bool hasCall(uint32_t id) const {
    const Expr& e = k.exprs[id];
    if (e.op == EOp::Call) return true;
    bool some = false;
    children(e, [&](uint32_t c) { some = some || hasCall(c); });
    return some;
  }
  template <class Fn>
  void children(const Expr& e, Fn&& fn) const {
    dig::children(k, e, fn);
  }

  // ---- new text ----
  uint32_t add(Expr e) {
    k.exprs.push_back(e);
    return static_cast<uint32_t>(k.exprs.size() - 1);
  }
  uint32_t constant(LogicVec v) {
    Expr e;
    e.op = EOp::Const, e.width = v.width(), e.a = static_cast<uint32_t>(k.consts.size());
    k.consts.push_back(std::move(v));
    return add(e);
  }
  uint32_t read(uint32_t o, uint8_t flags, uint32_t node) {
    Expr e;
    e.op = EOp::Read, e.a = o, e.width = k.objects[o].width, e.flags = flags, e.node = node;
    return add(e);
  }
  Instr assign(uint32_t o, uint32_t value, uint32_t scope, uint32_t node) {
    LVal l;
    l.obj = o, l.width = k.objects[o].width, l.node = node;
    k.lvals.push_back(l);
    Instr in;
    in.op = SOp::Assign, in.a = static_cast<uint32_t>(k.lvals.size() - 1), in.b = value, in.scope = scope,
    in.node = node;
    return in;
  }
  uint32_t object(uint32_t like, uint32_t width) {  // a variable of nobody's
    Object o = k.objects[like];
    o.kind = ObjKind::Var, o.net = elab::NetType::None, o.dir = elab::PortDir::None;
    o.isAuto = o.isPort = o.portDecl = o.initialised = false, o.routine = kNone32, o.delayNode = 0;
    if (width) o.width = width, o.range = Dim{int64_t(width) - 1, 0}, o.dims.clear(), o.count = 1;
    k.objects.push_back(o);
    const uint32_t id = static_cast<uint32_t>(k.objects.size() - 1);
    k.ort(id) = ObjRt{};
    return id;
  }
  using Map = std::map<uint32_t, uint32_t>;
  uint32_t copyList(uint32_t at, const std::function<uint32_t(uint32_t)>& each) {
    std::vector<uint32_t> v(k.extra.begin() + at, k.extra.begin() + at + 1 + k.extra[at]);
    bool same = true;
    for (size_t i = 1; i < v.size(); ++i) {
      const uint32_t n = each(v[i]);
      same = same && n == v[i], v[i] = n;
    }
    if (same) return at;
    k.extra.append(v.begin(), v.end());
    return static_cast<uint32_t>(k.extra.size() - v.size());
  }
  // The expression with each part replaced by what `each` says of it (kNone32: look inside).
  uint32_t copy(uint32_t id, const std::function<uint32_t(uint32_t)>& each) {
    if (const uint32_t n = each(id); n != kNone32) return n;
    const Expr e = k.exprs[id];
    Expr n = e;
    auto in = [&](uint32_t c) {
      return copy(c, each);
    };
    switch (e.op) {
      case EOp::Const:
      case EOp::RealConst:
      case EOp::Read:
      case EOp::Scope:
      case EOp::Empty: return id;
      case EOp::ReadElem:
      case EOp::Call:
      case EOp::SysCall: n.b = copyList(e.b, in); break;
      case EOp::Concat:
      case EOp::Resolve: n.a = copyList(e.a, in); break;
      case EOp::Repl: n.b = in(e.b); break;
      case EOp::PartSel:
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize:
      case EOp::ToReal:
      case EOp::ToVec: n.a = in(e.a); break;
      case EOp::Cond: n.a = in(e.a), n.b = in(e.b), n.c = in(e.c); break;
      default: n.a = in(e.a), n.b = in(e.b);
    }
    return n.a == e.a && n.b == e.b && n.c == e.c ? id : add(n);
  }
  uint32_t copyLval(uint32_t id, const std::function<uint32_t(uint32_t)>& object1,
                    const std::function<uint32_t(uint32_t)>& expr) {
    const LVal l = k.lvals[id];
    LVal n = l;
    if (l.op == LOp::Concat) {
      n.a = copyList(l.a, [&](uint32_t p) { return copyLval(p, object1, expr); });
    } else {
      if (l.obj != kNone32) n.obj = object1(l.obj);
      if (l.index != kNone32) n.index = copyList(l.index, expr);
      if (l.op == LOp::Bit || l.op == LOp::IdxPart) n.a = expr(l.a);
    }
    if (n.obj == l.obj && n.index == l.index && n.a == l.a) return id;
    k.lvals.push_back(n);
    return static_cast<uint32_t>(k.lvals.size() - 1);
  }
  // Where a `disable` at `pc` goes on, if the block that it names is one it stands in; else kNone32. In a body that
  // never waits nobody else can be in that block: ending it (10.3) is a jump.
  static uint32_t exitOf(const Code& c, uint32_t pc) {
    for (uint32_t i = pc; i-- > 0;)
      if (c.ins[i].op == SOp::ScopeEnter && c.ins[i].a == c.ins[pc].a && c.ins[i].b > pc) return c.ins[i].b;
    return kNone32;
  }
  // Every `disable` of a block it stands in becomes that jump; the blocks themselves are then no matter. False: it has
  // another one.
  static bool leaveBlocks(Code& c) {
    std::vector<Instr>& ins = c.ins;
    if (std::ranges::none_of(ins, [](const Instr& in) { return in.op == SOp::Disable; })) return true;
    Code to = c;
    for (uint32_t pc = 0; pc < ins.size(); ++pc) {
      Instr& in = to.ins[pc];
      if (in.op != SOp::Disable && in.op != SOp::ScopeEnter && in.op != SOp::ScopeLeave) continue;
      const uint32_t at = in.op == SOp::Disable ? exitOf(c, pc) : pc + 1;
      if (at == kNone32) return false;
      in.op = SOp::Jump, in.a = at, in.b = 0;
    }
    c = std::move(to);
    return true;
  }
  static bool counts(const Code& c) {  // a `repeat` that is not written out: its counter is lost where a jump leaves it
    return std::ranges::any_of(c.ins, [](const Instr& in) { return in.op == SOp::RepeatTest; });
  }
  // The blocks that no `disable` names (with an application, the VPI may) are no matter to a thread.
  std::set<uint32_t> disabled;
  void dropBlocks() {
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins)
        if (in.op == SOp::Disable) disabled.insert(in.a);
    for (Code& c : k.codes)
      for (uint32_t pc = 0; pc < c.ins.size(); ++pc)
        if (Instr& in = c.ins[pc]; (in.op == SOp::ScopeEnter || in.op == SOp::ScopeLeave) && !disabled.contains(in.a))
          in.op = SOp::Jump, in.a = pc + 1, in.b = 0;
  }
  // The statements of a routine at the end of `out`, with `map`'s variables in place of its own. `thread`: into one,
  // with its blocks and forks.
  void splice(Code& out, const Code& c, const Map& map, bool thread = false) {
    const uint32_t base = static_cast<uint32_t>(out.ins.size()), end = base + static_cast<uint32_t>(c.ins.size());
    auto obj = [&](uint32_t o) {
      auto it = map.find(o);
      return it == map.end() ? o : it->second;
    };
    const std::function<uint32_t(uint32_t)> each = [&](uint32_t id) {
      Expr n = k.exprs[id];
      if ((n.op != EOp::Read && n.op != EOp::ReadElem) || obj(n.a) == n.a) return kNone32;
      n.a = obj(n.a);
      if (n.op == EOp::ReadElem) n.b = copyList(n.b, [&](uint32_t i) { return copy(i, each); });
      return add(n);
    };
    auto expr = [&](uint32_t e) {
      return map.empty() ? e : copy(e, each);
    };
    for (const Instr& in : c.ins) {
      Instr n = in;
      if (thread && (in.op == SOp::Disable || in.op == SOp::ScopeEnter || in.op == SOp::ScopeLeave)) {
        if (in.op == SOp::ScopeEnter) n.b = base + in.b;
        out.ins.push_back(n);
        continue;
      }
      switch (in.op) {
        case SOp::Fork: n.a = copyList(in.a, [&](uint32_t to) { return base + to; }), n.b = base + in.b; break;
        case SOp::Return: n = Instr(), n.op = SOp::Jump, n.a = end, n.node = in.node, n.scope = in.scope; break;
        case SOp::Disable: {  // (decide: a block it stands in, or the task itself)
          const uint32_t at = exitOf(c, static_cast<uint32_t>(&in - c.ins.data()));
          n = Instr(), n.op = SOp::Jump, n.a = at == kNone32 ? end : base + at, n.node = in.node, n.scope = in.scope;
          break;
        }
        case SOp::Jump:
        case SOp::RepeatTest: n.a = base + in.a; break;
        case SOp::JumpIfNot: n.a = base + in.a, n.b = expr(in.b); break;
        case SOp::RepeatBegin: n.b = expr(in.b); break;
        case SOp::SysTask: n.b = copyList(in.b, expr); break;
        case SOp::Assign:
        case SOp::AssignNB: n.b = expr(in.b), n.a = copyLval(in.a, obj, expr); break;
        case SOp::Case: {
          n.a = expr(in.a), n.c = base + in.c;
          std::vector<uint32_t> t(k.extra.begin() + in.b, k.extra.begin() + in.b + 1 + k.extra[in.b]);
          for (uint32_t i = 0; i < t[0]; i += 2) t[1 + i] = expr(t[1 + i]), t[2 + i] += base;
          n.b = static_cast<uint32_t>(k.extra.size());
          k.extra.append(t.begin(), t.end());
          break;
        }
        case SOp::ScopeEnter:
          n = Instr(), n.op = SOp::Jump, n.a = static_cast<uint32_t>(out.ins.size()) + 1, n.node = in.node,
          n.scope = in.scope;
          break;  // nobody leaves it by `disable`
        case SOp::ScopeLeave:
          n = Instr(), n.op = SOp::Jump, n.a = static_cast<uint32_t>(out.ins.size()) + 1, n.node = in.node,
          n.scope = in.scope;
          break;
        case SOp::CallTask: {
          const uint32_t nIn = k.extra[in.b], len = 1 + 2 * nIn + 1 + 2 * k.extra[in.b + 1 + 2 * nIn];
          std::vector<uint32_t> t(k.extra.begin() + in.b, k.extra.begin() + in.b + len);
          for (uint32_t i = 0; i < nIn; ++i) t[2 + 2 * i] = expr(t[2 + 2 * i]);
          for (uint32_t i = 0; i < t[1 + 2 * nIn]; ++i)
            t[3 + 2 * nIn + 2 * i] = copyLval(t[3 + 2 * nIn + 2 * i], obj, expr);
          n.b = static_cast<uint32_t>(k.extra.size());
          k.extra.append(t.begin(), t.end());
          break;
        }
        default: break;
      }
      out.ins.push_back(n);
    }
  }
  // Statements that enter routine `rid` with the arguments `args` (by port; kNone32: an output) and
  // run it; its variables are `map`.
  void enter(Code& out, uint32_t rid, const std::vector<uint32_t>& args, Map& map, uint32_t scope, uint32_t node) {
    const elab::Routine x = k.routines[rid];
    for (uint32_t o : routines[rid].locals) map[o] = object(o, 0);
    if (x.automatic && !routines[rid].writesFirst)
      for (uint32_t o : routines[rid].locals)
        if (k.objects[o].count == 1)
          out.ins.push_back(assign(map[o], constant(LogicVec::filled(k.objects[o].width, Bit::X)), scope, node));
    for (uint32_t i = 0; i < x.ports.size(); ++i)
      if (args[i] != kNone32) out.ins.push_back(assign(map[x.ports[i]], args[i], scope, node));
    const Code c = k.codes[k.rrt(rid).code];
    splice(out, c, map);
    if (!shows || x.automatic) return;
    for (uint32_t o : routines[rid].locals) {
      uint32_t value = read(map[o], 0, node);
      if (when != kNone32) {
        Expr e;
        e.op = EOp::Cond, e.width = k.objects[o].width, e.a = when, e.b = value, e.c = read(o, 0, node), e.node = node;
        value = add(e);
      }
      out.ins.push_back(assign(o, value, scope, node));
      out.ins.back().op = SOp::Show;
    }
  }
  // `when` for an operand beside `cond`, evaluated unless that is known to be `not1`.
  uint32_t unless(uint32_t cond, Bit not1, uint32_t node) {
    Expr e;
    e.op = EOp::LogNot, e.width = 1, e.a = cond, e.node = node;
    const uint32_t inverted = add(e);
    e.op = EOp::CaseNe, e.a = inverted, e.b = constant(LogicVec(1, not1 == Bit::Zero));
    const uint32_t mine = add(e);
    if (when == kNone32) return mine;
    e.op = EOp::BitAnd, e.a = when, e.b = mine;
    return add(e);
  }
  uint32_t written(uint32_t id, Code& out,
                   uint32_t scope) {  // expression `id` without calls: their statements go to `out` before it
    if (!hasCall(id)) return id;
    return copy(id, [&](uint32_t in) -> uint32_t {
      const Expr e = k.exprs[in];
      if (shows && (e.op == EOp::Cond || e.op == EOp::LogAnd || e.op == EOp::LogOr) && hasCall(in)) {
        Expr n = e;
        const uint32_t outer = when;
        n.a = written(e.a, out, scope);
        const uint32_t first = unless(n.a, e.op == EOp::LogOr ? Bit::One : Bit::Zero, e.node),
                       second = e.op == EOp::Cond ? unless(n.a, Bit::One, e.node) : kNone32;
        when = first, n.b = written(e.b, out, scope);
        if (e.op == EOp::Cond) when = second, n.c = written(e.c, out, scope);
        when = outer;
        return add(n);
      }
      if (e.op != EOp::Call) return kNone32;
      std::vector<uint32_t> args;
      for (uint32_t i = 0; i < k.extra[e.b]; ++i) args.push_back(written(k.extra[e.b + 1 + i], out, scope));
      Map map;
      const uint32_t result = k.routines[e.a].result;
      enter(out, e.a, args, map, scope, e.node);
      return read(map.at(result), e.flags, e.node);  // (a variable of this call alone)
    });
  }
  // A place that is not always evaluated has a call of a routine that calls others, or a `case` item has a call: `when`
  // does not reach there.
  bool deep(uint32_t id, bool lazy) const {
    const Expr& e = k.exprs[id];
    bool some = false;
    if (e.op == EOp::Call && lazy)
      eachExpr(k.codes[k.rrt(e.a).code], [&](uint32_t c) { some = some || hasCall(c); }, [](uint32_t) {});
    const bool selects = e.op == EOp::Cond || e.op == EOp::LogAnd || e.op == EOp::LogOr;
    children(e, [&](uint32_t c) { some = some || deep(c, lazy || (selects && c != e.a)); });
    return some;
  }
  bool lvalCalls(uint32_t id) const {
    const LVal& l = k.lvals[id];
    bool some = false;
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) some = some || lvalCalls(k.extra[l.a + 1 + i]);
      return some;
    }
    if (l.index != kNone32)
      for (uint32_t i = 0; i < k.extra[l.index]; ++i) some = some || hasCall(k.extra[l.index + 1 + i]);
    return some || ((l.op == LOp::Bit || l.op == LOp::IdxPart) && hasCall(l.a));
  }
  // The code with every call written out; false: it has one that cannot be, or none (`some` says).
  bool inlineCalls(Code& c, bool& some) {
    for (int round = 0; round < 32; ++round) {  // a task may enable another
      bool calls = false, good = true;
      for (const Instr& in : c.ins) calls = calls || in.op == SOp::CallTask;
      eachExpr(
          c,
          [&](uint32_t e) {
            if (hasCall(e)) calls = true, good = good && callsGood(e);
          },
          [&](uint32_t l) { good = good && !lvalCalls(l); });
      if (!calls) return good;
      if (!good) return false;
      if (shows) {
        eachExpr(c, [&](uint32_t e) { good = good && !deep(e, false); }, [](uint32_t) {});
        for (const Instr& in : c.ins)
          for (uint32_t i = 0; in.op == SOp::Case && i < k.extra[in.b]; i += 2)
            good = good && !hasCall(k.extra[in.b + 1 + i]);
        if (!good) return false;
      }
      some = true;
      Code out;
      std::vector<uint32_t> at(c.ins.size() + 1);
      std::vector<std::pair<uint32_t, uint32_t>> own;  // (new place, old): its jumps are still the old ones
      for (uint32_t pc = 0; pc < c.ins.size(); ++pc) {
        at[pc] = static_cast<uint32_t>(out.ins.size());
        Instr in = c.ins[pc];
        if (out.ins.size() > 60000) return false;
        switch (in.op) {
          case SOp::Assign:
          case SOp::AssignNB:
          case SOp::JumpIfNot:
          case SOp::RepeatBegin: in.b = written(in.b, out, in.scope); break;
          case SOp::Case: {
            in.a = written(in.a, out, in.scope);
            std::vector<uint32_t> t(k.extra.begin() + in.b, k.extra.begin() + in.b + 1 + k.extra[in.b]);
            for (uint32_t i = 0; i < t[0]; i += 2) t[1 + i] = written(t[1 + i], out, in.scope);
            in.b = static_cast<uint32_t>(k.extra.size());
            k.extra.append(t.begin(), t.end());
            break;
          }
          case SOp::SysTask: in.b = copyList(in.b, [&](uint32_t e) { return written(e, out, in.scope); }); break;
          case SOp::CallTask: {
            const elab::Routine x = k.routines[in.a];
            if (!accept(in.a, in.node)) return false;
            const uint32_t nIn = k.extra[in.b], outs = in.b + 1 + 2 * nIn;
            std::vector<uint32_t> args(x.ports.size(), kNone32);
            for (uint32_t i = 0; i < nIn; ++i)
              for (uint32_t j = 0; j < x.ports.size(); ++j)
                if (x.ports[j] == k.extra[in.b + 1 + 2 * i])
                  args[j] = written(k.extra[in.b + 2 + 2 * i], out, in.scope);
            std::vector<std::pair<uint32_t, uint32_t>> back;
            for (uint32_t i = 0; i < k.extra[outs]; ++i)
              back.emplace_back(k.extra[outs + 1 + 2 * i], k.extra[outs + 2 + 2 * i]);
            Map map;
            enter(out, in.a, args, map, in.scope, in.node);
            for (auto& [formal, actual] : back) {
              if (!map.count(formal) || k.lvals[actual].isReal) return false;
              Instr give;
              give.op = SOp::Assign, give.a = actual, give.b = read(map.at(formal), 0, in.node), give.scope = in.scope,
              give.node = in.node;
              out.ins.push_back(give);
            }
            if (static_cast<uint32_t>(out.ins.size()) == at[pc]) {  // (nothing at all: a place for the jumps to it)
              Instr n;
              n.op = SOp::Jump, n.a = at[pc] + 1, n.scope = in.scope, n.node = in.node;
              out.ins.push_back(n);
            }
            continue;
          }
          default: break;
        }
        own.emplace_back(static_cast<uint32_t>(out.ins.size()), pc);
        out.ins.push_back(in);
      }
      at[c.ins.size()] = static_cast<uint32_t>(out.ins.size());
      relocate(out, own, at);
      c = std::move(out);
    }
    return false;
  }
  // The static tasks that a thread enables, delays, blocks, forks and all, in place of the calls: with the variables of
  // the task itself, so that threads which are in one at the same time share them as before (10.2.3). A call that
  // cannot be written out stays.
  static constexpr size_t kMostThread = 4096;  // statements, after all
  bool isOpen(uint32_t rid, uint32_t node) {   // its body can stand elsewhere
    const elab::Routine& x = k.routines[rid];
    if (auto it = openTasks.find(rid); it != openTasks.end()) return it->second;
    openTasks[rid] = false;  // (also while it is looked at)
    if (x.kind == elab::RoutineKind::Function || x.automatic || x.analog ||
        (!k.rrt(rid).compiled && (k.rrt(rid).compiling || !k.ensureCompiled(rid, node))))
      return false;
    for (uint32_t o : x.ports)
      if (!plainObject(o)) return false;
    return openTasks[rid] = true;
  }
  std::map<uint32_t, bool> openTasks;
  void inlineTasks(Code& c) {
    for (int round = 0; round < 32; ++round) {  // (a task may enable another, or itself: the length ends that)
      Code out;
      std::vector<uint32_t> at(c.ins.size() + 1);
      std::vector<std::pair<uint32_t, uint32_t>> own;  // (new place, old): its jumps are still the old ones
      size_t length = c.ins.size();
      for (uint32_t pc = 0; pc < c.ins.size(); ++pc) {
        at[pc] = static_cast<uint32_t>(out.ins.size());
        const Instr in = c.ins[pc];
        auto open = [&] {
          if (in.op != SOp::CallTask || !isOpen(in.a, in.node)) return false;
          const Code& body = k.codes[k.rrt(in.a).code];
          if (&body == &c || length + body.ins.size() + 8 > kMostThread) return false;
          const elab::Routine& x = k.routines[in.a];
          const uint32_t nIn = k.extra[in.b], outs = in.b + 1 + 2 * nIn;
          std::vector<uint32_t> objs;
          for (uint32_t i = 0; i < nIn; ++i) {
            const uint32_t e = k.extra[in.b + 2 + 2 * i];
            if (k.exprs[e].isReal()) return false;
            k.collectReads(e, objs);
          }
          for (uint32_t i = 0; i < k.extra[outs]; ++i)
            if (k.lvals[k.extra[outs + 2 + 2 * i]].isReal) return false;
          return std::ranges::none_of(objs, [&](uint32_t o) {
            return std::ranges::contains(x.ports, o);
          });  // (all are evaluated before the first is written)
        };
        if (!open()) {
          own.emplace_back(static_cast<uint32_t>(out.ins.size()), pc);
          out.ins.push_back(in);
          continue;
        }
        const uint32_t nIn = k.extra[in.b], outs = in.b + 1 + 2 * nIn, scope = k.routines[in.a].scope;
        const size_t enter = out.ins.size();
        const bool leaves =
            disabled.contains(scope);  // the enable is then a block (its outputs are not written if it is disabled)
        auto block = [&](SOp op) {
          Instr n;
          n.op = op, n.a = scope, n.scope = in.scope, n.node = in.node;
          if (leaves) out.ins.push_back(n);
        };
        block(SOp::ScopeEnter);
        for (uint32_t i = 0; i < nIn; ++i)
          out.ins.push_back(assign(k.extra[in.b + 1 + 2 * i], k.extra[in.b + 2 + 2 * i], in.scope, in.node));
        const Code body = k.codes[k.rrt(in.a).code];
        length += body.ins.size();
        splice(out, body, {}, true);
        for (uint32_t i = 0; i < k.extra[outs]; ++i) {
          Instr give;
          give.op = SOp::Assign, give.a = k.extra[outs + 2 + 2 * i],
          give.b = read(k.extra[outs + 1 + 2 * i], 0, in.node), give.scope = in.scope, give.node = in.node;
          out.ins.push_back(give);
        }
        block(SOp::ScopeLeave);
        if (leaves) out.ins[enter].b = static_cast<uint32_t>(out.ins.size());
        Instr on;  // (a place to go on at, for the jumps to its end)
        on.op = SOp::Jump, on.a = static_cast<uint32_t>(out.ins.size()) + 1, on.scope = in.scope, on.node = in.node;
        out.ins.push_back(on);
      }
      if (own.size() == c.ins.size()) return;
      at[c.ins.size()] = static_cast<uint32_t>(out.ins.size());
      relocate(out, own, at);
      c = std::move(out);
    }
  }
  // Functions that only compute, in a thread: their statements before the one that calls them. Those that cannot be
  // written out stay calls.
  void inlineFunctions(Code& c) {
    Code out;
    std::vector<uint32_t> at(c.ins.size() + 1);
    std::vector<std::pair<uint32_t, uint32_t>> own;
    for (uint32_t pc = 0; pc < c.ins.size(); ++pc) {
      at[pc] = static_cast<uint32_t>(out.ins.size());
      Instr in = c.ins[pc];
      const bool value =
          in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::JumpIfNot || in.op == SOp::RepeatBegin;
      if (uint32_t& e = value ? in.b : in.a; (value || in.op == SOp::Case) && out.ins.size() < kMostThread &&
                                             hasCall(e) && callsGood(e) && !(shows && deep(e, false)))
        e = written(e, out, in.scope);
      own.emplace_back(static_cast<uint32_t>(out.ins.size()), pc);
      out.ins.push_back(in);
    }
    if (out.ins.size() == c.ins.size()) return;
    at[c.ins.size()] = static_cast<uint32_t>(out.ins.size());
    relocate(out, own, at);
    c = std::move(out);
  }
  void relocate(Code& out, const std::vector<std::pair<uint32_t, uint32_t>>& own, const std::vector<uint32_t>& at) {
    for (auto& [n, pc] : own) {
      Instr& in = out.ins[n];
      if (in.op == SOp::Jump || in.op == SOp::JumpIfNot || in.op == SOp::RepeatTest) in.a = at[in.a];
      if (in.op == SOp::ScopeEnter || in.op == SOp::Fork) in.b = at[in.b];
      if (in.op == SOp::Fork) {
        in.a = copyList(in.a, [&](uint32_t to) { return at[to]; });
        continue;
      }
      if (in.op != SOp::Case) continue;
      in.c = at[in.c];
      std::vector<uint32_t> t(k.extra.begin() + in.b, k.extra.begin() + in.b + 1 + k.extra[in.b]);
      for (uint32_t i = 0; i < t[0]; i += 2) t[2 + i] = at[t[2 + i]];
      in.b = static_cast<uint32_t>(k.extra.size());
      k.extra.append(t.begin(), t.end());
    }
  }
  // Loops written out, their variables' values in place of them. False: some loop has no constant length.
  bool expand(Code& c) {
    Code flat;
    if (!unrollLoops(k, c, flat, this)) return false;
    for (Instr& in : flat.ins)
      if (in.op == SOp::Case) {  // as in a code: its table in Design::extra
        const std::vector<uint32_t> t = flat.caseTables[in.b];
        in.b = static_cast<uint32_t>(k.extra.size());
        k.extra.append(t.begin(), t.end());
      }
    flat.caseTables.clear();
    c = std::move(flat);
    return true;
  }
  // The routines that nobody calls any more are empty: what they wrote or read is no matter to the plan.
  void dropUnused() {
    std::set<uint32_t> used;
    std::vector<uint32_t> todo;
    auto call = [&](uint32_t r) {
      if (used.insert(r).second) todo.push_back(r);
    };
    std::function<void(uint32_t)> expr = [&](uint32_t id) {
      const Expr& e = k.exprs[id];
      if (e.op == EOp::Call) call(e.a);
      children(e, expr);
    };
    std::function<void(uint32_t)> lval = [&](uint32_t id) {
      const LVal& l = k.lvals[id];
      if (l.op == LOp::Concat) {
        for (uint32_t i = 0; i < k.extra[l.a]; ++i) lval(k.extra[l.a + 1 + i]);
        return;
      }
      if (l.index != kNone32)
        for (uint32_t i = 0; i < k.extra[l.index]; ++i) expr(k.extra[l.index + 1 + i]);
      if (l.op == LOp::Bit || l.op == LOp::IdxPart) expr(l.a);
    };
    auto code = [&](uint32_t c) {
      eachExpr(k.codes[c], expr, lval);
      for (const Instr& in : k.codes[c].ins)
        if (in.op == SOp::CallTask) call(in.a);
    };
    std::set<uint32_t> own;
    for (uint32_t r = 0; r < k.routines.size(); ++r)
      if (k.rrt(r).compiled) own.insert(k.rrt(r).code);
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      if (!own.count(c)) code(c);
    // What may name one elsewhere: everything that is not a statement.
    for (const ContAssign& a : k.assigns) expr(a.expr);
    for (const Gate& g : k.gates)
      for (uint32_t e : g.inputs) expr(e);
    for (const EventControl& e : k.eventControls)
      for (const EventItem& i : e.items) expr(i.expr);
    while (!todo.empty()) {
      const uint32_t r = todo.back();
      todo.pop_back();
      if (k.rrt(r).compiled) code(k.rrt(r).code);
    }
    for (uint32_t r = 0; r < k.routines.size(); ++r)
      if (((routines.count(r) && routines[r].state == 2) || (openTasks.count(r) && openTasks[r])) && !used.count(r) &&
          k.rrt(r).compiled) {
        std::vector<Instr>& ins = k.codes[k.rrt(r).code].ins;
        ins = {ins.back()};  // Return
      }
  }
  static bool loops(const Code& c) {
    for (uint32_t pc = 1; pc + 1 < c.ins.size(); ++pc)
      if (c.ins[pc].op == SOp::Jump && c.ins[pc].a <= pc) return true;
    return false;
  }
};

// Primitives as processes and assignments (udp_plan.cpp); per gate: it is one no more.
std::vector<uint8_t> lowerUdps(Kernel& k, Rewriter& w);
// Whether a latch between flip-flops that are primitives (`clocked`) and a `<=` keeps them from becoming processes (src/dig/udp_latches.cpp).
// `delayed`, `slow`: an assignment, a gate that gives its output later.
bool latchesCloseLate(const Kernel& k, const Rewriter& w, const std::function<bool(const Gate&)>& clocked,
                      const std::function<bool(const ContAssign&)>& delayed,
                      const std::function<bool(const Gate&)>& slow);

}  // namespace vams::dig
