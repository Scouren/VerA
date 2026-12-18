// The kernel of compiled digital Verilog: src/run/digital_kernel.cpp and
// src/run/digital_eval.cpp (the reference simulator) without the syntax tree. Processes
// are threads on the stratified queue of IEEE 1364-2005 clause 11; a thread runs its
// compiled body (vd_code_fn) or, for a body the compiler left out, `step`, which is the
// reference simulator's instruction interpreter. Keep the two files in step.
#include <algorithm>
#include <cmath>
#include <cstddef>

#include "vams_dig.h"

namespace vams::vd {

static_assert(offsetof(Thread, pc) == 0 && offsetof(Thread, tid) == 4, "generated code reads Thread::pc and Thread::tid there");

Rt::Rt(Image&& image, elab::Design&& d, const vd_program* program)
    : elab::ExprEval(*new elab::Design(std::move(d))),
      img(std::move(image)),
      design(const_cast<elab::Design&>(d_)),
      prog(program),
      objects(img.objects),
      exprs(design.exprs),
      extra(design.extra),
      lvals(img.lvals),
      codes(img.codes),
      eventControls(img.eventControls),
      assigns(img.assigns),
      drivers(img.drivers),
      gates(img.gates),
      switches(img.switches),
      objSwitches(img.objSwitches),
      paths(img.paths),
      portPaths(img.portPaths),
      timingChecks(img.timingChecks),
      scopes(img.scopes),
      routines(img.routines),
      watchers(img.watchers),
      objDrivers(img.objDrivers) {
  precision = img.precision;
  hot.rt = this;
  vals.resize(img.numVals);
  reals.assign(img.numReals, 0.0);
  hot.vals = vals.data();
  hot.reals = reals.data();
  for (const UdpImg& u : img.udps) {
    sim::UdpTable t;
    size_t bad = 0;
    t.build(u.inputs, u.sequential, u.rows, bad);
    udpTables.push_back(std::move(t));
  }
  for (PathRt& p : paths) p.srcLast.assign(p.srcExprs.size(), LogicVec());
  fio.toStdout = [this](std::string_view text) { out += text; };
  fio.sourceDir = img.sourceDir;
}

// ---- storage ---------------------------------------------------------------------------------------
void Rt::initObject(uint32_t id) {
  // A net starts at z until its drivers are resolved; a variable at x; a real at 0 (4.2.2).
  const Object& o = objects[id];
  if (o.isAuto || img.slot[id] == kNone) return;
  if (o.kind == ObjKind::Real) {
    for (uint32_t i = 0; i < o.count; ++i) reals[img.slot[id] + i] = 0.0;
    return;
  }
  LogicVec init = o.kind == ObjKind::Event ? LogicVec(32, 0) : LogicVec::filled(o.width, o.kind == ObjKind::Net ? Bit::Z : Bit::X);
  for (uint32_t i = 0; i < o.count; ++i) vals[img.slot[id] + i] = init;
}

namespace {
Frame* frameOf(std::vector<std::shared_ptr<Frame>>* frames, uint32_t routine) {
  if (!frames) return nullptr;
  for (size_t i = frames->size(); i-- > 0;)
    if ((*frames)[i]->routine == routine) return (*frames)[i].get();
  return nullptr;
}
}  // namespace

LogicVec& Rt::objVal(uint32_t id, uint32_t elem) {
  const Object& o = objects[id];
  if (o.isAuto) {
    Frame* f = frameOf(curFrames, o.routine);
    static LogicVec dummy;
    if (!f || img.slot[id] + elem >= f->vals.size()) {
      dummy = LogicVec::filled(o.width, Bit::X);   // read outside any activation (a hierarchical reference): x
      return dummy;
    }
    return f->vals[img.slot[id] + elem];
  }
  return vals[img.slot[id] + elem];
}

double& Rt::objReal(uint32_t id, uint32_t elem) {
  const Object& o = objects[id];
  if (o.isAuto) {
    Frame* f = frameOf(curFrames, o.routine);
    static double dummy;
    if (!f || img.slot[id] + elem >= f->reals.size()) {
      dummy = 0.0;
      return dummy;
    }
    return f->reals[img.slot[id] + elem];
  }
  return reals[img.slot[id] + elem];
}

void Rt::collectReads(uint32_t expr, std::vector<uint32_t>& objs) const {
  const Expr& e = exprs[expr];
  auto list = [&](uint32_t at) {
    for (uint32_t i = 0; i < extra[at]; ++i) collectReads(extra[at + 1 + i], objs);
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst:
    case EOp::Scope:
    case EOp::Empty: return;
    case EOp::Read: objs.push_back(e.a); return;
    case EOp::ReadElem:
      objs.push_back(e.a);
      list(e.b);
      return;
    case EOp::Concat: list(e.a); return;
    case EOp::Repl: collectReads(e.b, objs); return;
    case EOp::Call:
    case EOp::SysCall: list(e.b); return;
    case EOp::BitSel:
    case EOp::IdxPartSel:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      return;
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
    case EOp::ToVec: collectReads(e.a, objs); return;
    case EOp::Cond:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      collectReads(e.c, objs);
      return;
    default:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      return;
  }
}

// ---- writing -----------------------------------------------------------------------------------------
void Rt::resolveLval(uint32_t lval, std::vector<ResolvedLval>& out) {
  const LVal l = lvals[lval];
  if (l.op == LOp::Concat) {
    for (uint32_t i = 0; i < extra[l.a]; ++i) resolveLval(extra[l.a + 1 + i], out);
    return;
  }
  ResolvedLval r{l.obj, 0, 0, l.width, l.obj != kNone, l.isReal};
  if (!r.valid) {
    out.push_back(r);
    return;
  }
  r.obj = rep(l.obj);
  const Object& o = objects[r.obj];
  if (l.index != kNone && !elemIndex(o, l.index, r.elem)) r.valid = false;   // an invalid index: the write has no effect (5.2.2)
  elab::I128 wi = 0;
  switch (l.op) {
    case LOp::Bit:
      if (evalIndex(l.a, wi) && o.range.offset(wi) >= 0) r.lo = o.range.offset(wi);
      else r.valid = false;
      break;
    case LOp::Part: r.lo = static_cast<int32_t>(l.a); break;
    case LOp::IdxPart:
      if (evalIndex(l.a, wi)) r.lo = o.range.indexedLow(wi, l.width, l.b != 0);
      else r.valid = false;
      break;
    default: break;
  }
  out.push_back(r);
}

void Rt::assign(uint32_t lval, const Value& v) {
  const LVal& l = lvals[lval];
  if (l.op != LOp::Concat) {
    std::vector<ResolvedLval> one;
    resolveLval(lval, one);
    const ResolvedLval& r = one[0];
    if (!r.valid) return;
    if (r.isReal) writeReal(r.obj, r.elem, v.isReal ? v.r : lv::toReal(v.v, true));
    else writeBits(r.obj, r.elem, r.lo, v.isReal ? lv::fromReal(v.r, r.width) : (v.v.width() == r.width ? v.v : lv::resize(v.v, r.width, false)), true);
    return;
  }
  // A concatenation: the rightmost target takes the least significant bits (9.2).
  std::vector<ResolvedLval> parts;
  resolveLval(lval, parts);
  LogicVec whole = v.isReal ? lv::fromReal(v.r, l.width) : v.v;
  int64_t pos = 0;
  for (size_t i = parts.size(); i-- > 0;) {
    const ResolvedLval& r = parts[i];
    if (r.valid && !r.isReal) writeBits(r.obj, r.elem, r.lo, lv::select(whole, pos, r.width), true);
    pos += r.width;
  }
}

void Rt::writeBits(uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v, bool) {
  const Object& o = objects[obj];
  // A variable held by assign or force ignores procedural writes (9.3).
  if (!overrideWriting && !objOverrides.empty() && o.kind != ObjKind::Net && variableHeld(obj, elem)) return;
  LogicVec& cur = objVal(obj, elem);
  if (lo == 0 && v.width() == cur.width()) {
    if (cur == v) return;
    cur = v;
  } else {
    LogicVec next = cur;
    lv::assignPart(next, lo, v);
    if (next == cur) return;
    cur = std::move(next);
  }
  if (!o.isAuto) changed(obj);
}

void Rt::writeReal(uint32_t obj, uint32_t elem, double r) {
  const Object& o = objects[obj];
  if (!overrideWriting && !objOverrides.empty() && variableHeld(obj, elem)) return;
  double& cur = objReal(obj, elem);
  bool differs = cur != r && !(std::isnan(cur) && std::isnan(r));
  cur = r;
  if (differs && !o.isAuto) changed(obj);
}

void Rt::changed(uint32_t obj) {
  if (elaborating) return;
  notify(obj);
}

// ---- functions (10.4) -----------------------------------------------------------------------------------
Value Rt::callFunction(uint32_t rid, uint32_t argList, uint32_t node) {
  const RoutineImg& r = routines[rid];
  const Object& result = objects[r.result];
  if (++callDepth > 2000) {
    --callDepth;
    runTimeError(node, "function `" + r.name + "` recursed more than 2000 levels deep");
    finished = true;
    return Value{LogicVec::filled(result.width, Bit::X), 0.0, result.kind == ObjKind::Real};
  }
  uint32_t n = extra[argList];
  std::vector<Value> args(n);
  for (uint32_t i = 0; i < n; ++i) args[i] = eval(extra[argList + 1 + i]);
  Thread th;
  if (curFrames) th.frames = *curFrames;
  if (r.automatic) {
    auto f = std::make_shared<Frame>();
    f->routine = rid;
    f->vals.resize(r.frameVals);
    f->reals.assign(r.frameReals, 0.0);
    for (uint32_t oid : r.autoObjects) {
      const Object& o = objects[oid];
      if (o.kind != ObjKind::Real)
        for (uint32_t k = 0; k < o.count; ++k) f->vals[img.slot[oid] + k] = LogicVec::filled(o.width, Bit::X);
    }
    th.frames.push_back(std::move(f));
  }
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  uint32_t savedThread = curThread, savedScope = curScope;
  curFrames = &th.frames;
  for (uint32_t i = 0; i < n && i < r.ports.size(); ++i) {
    const Object& p = objects[r.ports[i]];
    if (p.kind == ObjKind::Real) objReal(r.ports[i], 0) = args[i].isReal ? args[i].r : lv::toReal(args[i].v, true);
    else objVal(r.ports[i], 0) = args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false);
  }
  th.code = r.code;
  th.pc = 0;
  th.tid = kNone;
  th.homeScope = r.scope;
  // The body runs to its Return; a function cannot suspend (10.4.4). A body that runs more
  // statements than a time slot may is a runaway.
  uint64_t savedBudget = stepBudget;
  stepBudget = statements + img.eventBudget;
  if (!finished && runCode(th) == 2) {
    runTimeError(node, "function `" + r.name + "` does not return");
    finished = true;
  }
  stepBudget = savedBudget;
  Value out;
  if (result.kind == ObjKind::Real) {
    out.isReal = true;
    out.r = objReal(r.result, 0);
  } else {
    out.v = objVal(r.result, 0);
  }
  curFrames = savedFrames;
  curThread = savedThread;
  curScope = savedScope;
  --callDepth;
  return out;
}

// ---- time ----------------------------------------------------------------------------------------
uint64_t Rt::delayTicks(double amount, uint32_t scope) const {
  if (!(amount > 0.0)) return 0;
  const ScopeImg& s = scopes[scope];
  double inPrec = std::round(amount * std::pow(10.0, s.timeUnit - s.timePrec));
  double ticks = inPrec * std::pow(10.0, s.timePrec - precision);
  if (ticks >= 18446744073709551615.0) return UINT64_MAX / 2;
  return static_cast<uint64_t>(std::llround(ticks));
}

uint64_t Rt::delayOf(uint32_t expr, uint32_t scope) {
  if (exprs[expr].isReal()) return delayTicks(evalReal(expr), scope);
  LogicVec v = evalVec(expr);
  if (v.hasUnknown()) return 0;   // an unknown delay is no delay (9.7.1)
  return delayTicks(lv::toReal(v, false), scope);
}

// ---- threads ----------------------------------------------------------------------------------------
uint32_t Rt::spawnThread(uint32_t code, uint32_t pc, uint32_t scope) {
  uint32_t id;
  if (!freeThreads.empty()) {
    id = freeThreads.back();
    freeThreads.pop_back();
    uint64_t gen = threads[id].gen + 1;
    threads[id] = Thread();
    threads[id].gen = gen;
  } else {
    id = static_cast<uint32_t>(threads.size());
    threads.emplace_back();
  }
  Thread& t = threads[id];
  t.code = code;
  t.pc = pc;
  t.tid = id;
  t.homeScope = scope;
  t.state = ThreadState::Waiting;
  return id;
}

void Rt::wake(uint32_t tid) {
  Thread& th = threads[tid];
  if (th.state != ThreadState::Waiting) return;
  for (uint32_t w : th.waiters) {
    waiters[w].live = false;
    waiters[w].frames.clear();
    freeWaiters.push_back(w);
  }
  th.waiters.clear();
  ++th.gen;
  Event ev;
  ev.kind = Event::Resume;
  ev.a = tid;
  ev.gen = th.gen;
  schedule(now, std::move(ev), 0);
}

void Rt::endThread(uint32_t tid) {
  Thread& th = threads[tid];
  for (uint32_t w : th.waiters) {
    waiters[w].live = false;
    waiters[w].frames.clear();
    freeWaiters.push_back(w);
  }
  th.waiters.clear();
  th.state = ThreadState::Done;
  ++th.gen;
  uint32_t parent = th.parent;
  th.parent = kNone;
  th.frames.clear();
  th.scopes.clear();
  th.calls.clear();
  freeThreads.push_back(tid);
  if (parent != kNone) {
    Thread& p = threads[parent];
    if (p.waitingJoin && p.joinCount > 0 && --p.joinCount == 0) {
      p.waitingJoin = false;
      p.pc = p.joinTarget;
      wake(parent);
    }
  }
}

void Rt::registerWait(uint32_t tid, uint32_t ecId) {
  Thread& th = threads[tid];
  const EventControl& ec = eventControls[ecId];
  std::vector<std::shared_ptr<Frame>>* saved = curFrames;
  curFrames = &th.frames;
  for (size_t i = 0; i < ec.items.size(); ++i) {
    uint32_t wid;
    if (!freeWaiters.empty()) {
      wid = freeWaiters.back();
      freeWaiters.pop_back();
    } else {
      wid = static_cast<uint32_t>(waiters.size());
      waiters.emplace_back();
    }
    Waiter& w = waiters[wid];
    w.thread = tid;
    w.gen = th.gen;
    w.expr = ec.items[i].expr;
    w.edge = ec.items[i].edge;
    w.live = true;
    w.serial = ++waiterSerial;
    w.isReal = exprs[w.expr].isReal();
    w.frames = th.frames;
    if (w.edge != 4) {
      if (w.isReal) w.lastReal = evalReal(w.expr);
      else w.last = evalNarrowCompiled(w.expr);
    }
    th.waiters.push_back(wid);
    for (uint32_t o : ec.deps[i]) watch(o, Watch{Watch::Waiter, wid, w.serial});
  }
  curFrames = saved;
}

void Rt::registerCondWait(uint32_t tid, uint32_t cond) {
  Thread& th = threads[tid];
  uint32_t wid;
  if (!freeWaiters.empty()) {
    wid = freeWaiters.back();
    freeWaiters.pop_back();
  } else {
    wid = static_cast<uint32_t>(waiters.size());
    waiters.emplace_back();
  }
  Waiter& w = waiters[wid];
  w.thread = tid;
  w.gen = th.gen;
  w.expr = cond;
  w.edge = 3;
  w.live = true;
  w.serial = ++waiterSerial;
  w.isReal = false;
  w.frames = th.frames;
  th.waiters.push_back(wid);
  std::vector<uint32_t> deps;
  collectReads(cond, deps);
  std::sort(deps.begin(), deps.end());
  deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
  for (uint32_t o : deps) watch(o, Watch{Watch::Waiter, wid, w.serial});
}

// The value of an expression through the function the compiler made for it, if any.
bool Rt::compiledVec(uint32_t expr, LogicVec& out) {
  if (!prog || expr >= prog->numExprs || !prog->exprs[expr]) return false;
  uint64_t w[2];
  prog->exprs[expr](&hot, w);
  uint32_t width = exprs[expr].width;
  out = LogicVec(width);
  out.a()[0] = w[0];
  out.b()[0] = w[1];
  return true;
}
LogicVec Rt::evalNarrowCompiled(uint32_t expr) {
  LogicVec v;
  if (compiledVec(expr, v)) return v;
  return evalVec(expr);
}

// An object a waiter depends on changed: does its event occur (9.7.2, Table 9-2)?
void Rt::checkWaiter(uint32_t wid) {
  Waiter& w = waiters[wid];
  std::vector<std::shared_ptr<Frame>>* saved = curFrames;
  curFrames = &w.frames;
  bool fire = false;
  if (w.edge == 4) {
    fire = true;
  } else if (w.edge == 3) {
    fire = evalCond(w.expr) == Bit::One;
  } else if (w.isReal) {
    double r = evalReal(w.expr);
    fire = r != w.lastReal;
    w.lastReal = r;
  } else {
    LogicVec v = evalNarrowCompiled(w.expr);
    if (w.edge == 0) {
      fire = !(v == w.last);
    } else {
      Bit from = w.last.bit(0), to = v.bit(0);
      bool rising = (from == Bit::Zero && to != Bit::Zero) || (from != Bit::One && to == Bit::One);
      bool falling = (from == Bit::One && to != Bit::One) || (from != Bit::Zero && to == Bit::Zero);
      if (from == to) rising = falling = false;
      if ((from == Bit::X || from == Bit::Z) && (to == Bit::X || to == Bit::Z)) rising = falling = false;
      fire = w.edge == 1 ? rising : falling;
    }
    w.last = std::move(v);
  }
  curFrames = saved;
  if (fire) wake(w.thread);
}

void Rt::strengthChanged(uint32_t obj) {
  obj = rep(obj);
  if (elaborating || obj >= watchers.size()) return;
  for (const Watch& w : watchers[obj])
    if (w.kind == Watch::Gate && !gates[w.id].pending) {
      gates[w.id].pending = true;
      Event ev;
      ev.kind = Event::EvalGate;
      ev.a = w.id;
      schedule(now, std::move(ev), 0);
    }
}

void Rt::notify(uint32_t obj) {
  obj = rep(obj);
  if (obj >= watchers.size()) return;
  bool stale = false;
  size_t n = watchers[obj].size();
  for (size_t i = 0; i < n; ++i) {
    Watch w = watchers[obj][i];
    switch (w.kind) {
      case Watch::Waiter:
        if (!waiters[w.id].live || waiters[w.id].serial != w.serial) {
          stale = true;
          break;
        }
        checkWaiter(w.id);
        break;
      case Watch::Assign:
        if (!assigns[w.id].pending) {
          assigns[w.id].pending = true;
          Event ev;
          ev.kind = Event::EvalAssign;
          ev.a = w.id;
          schedule(now, std::move(ev), 0);
        }
        break;
      case Watch::Gate:
        if (!gates[w.id].pending) {
          gates[w.id].pending = true;
          Event ev;
          ev.kind = Event::EvalGate;
          ev.a = w.id;
          schedule(now, std::move(ev), 0);
        }
        break;
      case Watch::Monitor: monitorTouched(w.id, w.serial); break;
      case Watch::Timing: timingEvent(w.id); break;
      case Watch::Switch: switchControl(w.id); break;
      case Watch::Override:
        if (overrides[w.id].live && !overrides[w.id].pending) {
          overrides[w.id].pending = true;
          Event ev;
          ev.kind = Event::OverrideEval;
          ev.a = w.id;
          schedule(now, std::move(ev), 0);
        }
        break;
      case Watch::PathSource: pathSourceChanged(w.id); break;
      case Watch::Pla:
        if (!plas[w.id].pending) {
          plas[w.id].pending = true;
          Event ev;
          ev.kind = Event::PlaEval;
          ev.a = w.id;
          schedule(now, std::move(ev), 0);
        }
        break;
    }
  }
  if (stale) {
    std::vector<Watch>& list = watchers[obj];
    list.erase(std::remove_if(list.begin(), list.end(), [&](const Watch& w) { return w.kind == Watch::Waiter && (!waiters[w.id].live || waiters[w.id].serial != w.serial); }),
               list.end());
  }
}

void Rt::disableScope(uint32_t scope, uint32_t byThread) {
  for (uint32_t t = 0; t < threads.size(); ++t) {
    Thread& th = threads[t];
    if (th.state == ThreadState::Done) continue;
    size_t at = th.scopes.size();
    for (size_t i = 0; i < th.scopes.size(); ++i)
      if (th.scopes[i].scope == scope) {
        at = i;
        break;
      }
    if (at == th.scopes.size()) continue;
    ScopeEntry entry = th.scopes[at];
    if (entry.inherited) {
      th.parent = kNone;
      endThread(t);
      continue;
    }
    if (entry.isCall) {
      CallEntry ce = th.calls[entry.callDepth];
      th.calls.resize(entry.callDepth);
      th.code = ce.code;
      th.pc = ce.pc;
    } else {
      th.calls.resize(entry.callDepth);
      th.code = entry.code;
      th.pc = entry.exit;
    }
    th.frames.resize(std::min<size_t>(th.frames.size(), entry.frameDepth));
    th.loops.resize(std::min<size_t>(th.loops.size(), entry.loopDepth));
    th.temps.resize(std::min<size_t>(th.temps.size(), entry.tempDepth));
    th.scopes.resize(at);
    th.waitingJoin = false;
    th.joinCount = 0;
    if (t == byThread) continue;
    if (th.state == ThreadState::Waiting) wake(t);
  }
}

// ---- executing statements ------------------------------------------------------------------------------
void Rt::scheduleNba(const std::vector<Thread::NbaPart>& parts, const LogicVec& value, double real, uint64_t time) {
  int64_t pos = 0;
  for (size_t i = parts.size(); i-- > 0;) {
    const Thread::NbaPart& p = parts[i];
    if (p.valid) {
      Event ev;
      ev.a = p.obj;
      ev.b = p.elem;
      ev.lo = p.lo;
      ev.width = p.width;
      if (p.isReal) {
        ev.kind = Event::NbaReal;
        ev.real = real;
      } else {
        ev.kind = Event::Nba;
        ev.value = parts.size() == 1 && value.width() == p.width ? value : lv::select(value, pos, p.width);
      }
      schedule(time, std::move(ev), 2);
    }
    pos += p.width;
  }
}

// One instruction (the reference simulator's Sim::step). False when the thread stops.
bool Rt::step(Thread& th, uint32_t tid) {
  if (th.pc >= codes[th.code].ins.size()) {
    th.state = ThreadState::Done;
    return false;
  }
  const Instr in = codes[th.code].ins[th.pc];
  curScope = in.scope;
  ++statements;
  auto noTiming = [&](const char* what) {
    runTimeError(in.node, std::string(what) + " in a function");
    th.state = ThreadState::Done;
    return false;
  };
  switch (in.op) {
    case SOp::Assign: {
      Value v = eval(in.b);
      assign(in.a, v);
      ++th.pc;
      return !finished;
    }
    case SOp::AssignNB: {
      Value v = eval(in.b);
      std::vector<ResolvedLval> resolved;
      resolveLval(in.a, resolved);
      std::vector<Thread::NbaPart> parts;
      for (const ResolvedLval& r : resolved) parts.push_back(Thread::NbaPart{r.obj, r.elem, r.lo, r.width, r.valid, r.isReal});
      LogicVec bits = v.isReal ? lv::fromReal(v.r, lvals[in.a].width) : v.v;
      double real = v.isReal ? v.r : lv::toReal(v.v, exprs[in.b].isSigned());
      ++th.pc;
      if (in.c == kNone) {
        scheduleNba(parts, bits, real, now);
        return true;
      }
      uint32_t tk = extra[in.c + 1], a = extra[in.c + 2], b = extra[in.c + 3];
      if (tk == 1) {
        scheduleNba(parts, bits, real, now + delayOf(a, in.scope));
        return true;
      }
      int64_t repeat = 1;
      if (tk == 3 && !evalInt(b, repeat)) repeat = 0;
      if (repeat <= 0) {
        scheduleNba(parts, bits, real, now);
        return true;
      }
      uint32_t helper = spawnThread(th.code, th.pc, in.scope);
      Thread& h = threads[helper];
      h.detached = true;
      h.frames = th.frames;
      h.nbaParts = std::move(parts);
      h.nbaValue = std::move(bits);
      h.nbaReal = real;
      h.nbaEvent = a;
      h.nbaRepeat = repeat;
      registerWait(helper, a);
      return true;
    }
    case SOp::Eval:
      th.temps.push_back(eval(in.b));
      ++th.pc;
      return !finished;
    case SOp::AssignTemp: {
      Value v = std::move(th.temps.back());
      th.temps.pop_back();
      assign(in.a, v);
      ++th.pc;
      return true;
    }
    case SOp::Jump:
      if ((in.flags & 1) && !th.temps.empty()) th.temps.pop_back();
      th.pc = in.a;
      return true;
    case SOp::JumpIfNot:
      th.pc = evalCond(in.b) == Bit::One ? th.pc + 1 : in.a;
      return !finished;
    case SOp::Case: {
      uint32_t n = extra[in.b];
      uint32_t target = in.c;
      if (exprs[in.a].isReal()) {
        double sel = evalReal(in.a);
        for (uint32_t i = 0; i < n; i += 2)
          if (evalReal(extra[in.b + 1 + i]) == sel) {
            target = extra[in.b + 2 + i];
            break;
          }
      } else {
        LogicVec sel = evalVec(in.a);
        for (uint32_t i = 0; i < n; i += 2) {
          LogicVec item = evalVec(extra[in.b + 1 + i]);
          bool match = in.flags == 0 ? lv::caseEq(sel, item) : lv::caseMatch(sel, item, true, in.flags == 2);
          if (match) {
            target = extra[in.b + 2 + i];
            break;
          }
        }
      }
      th.pc = target;
      return !finished;
    }
    case SOp::RepeatBegin: {
      int64_t n = 0;
      if (!evalInt(in.b, n) || n < 0) n = 0;
      th.loops.push_back(n);
      ++th.pc;
      return true;
    }
    case SOp::RepeatTest:
      if (th.loops.empty() || th.loops.back() <= 0) {
        if (!th.loops.empty()) th.loops.pop_back();
        th.pc = in.a;
      } else {
        --th.loops.back();
        ++th.pc;
      }
      return true;
    case SOp::Delay: {
      if (tid == kNone) return noTiming("a delay");
      uint64_t ticks = delayOf(in.b, in.scope);
      ++th.pc;
      th.state = ThreadState::Waiting;
      ++th.gen;
      Event ev;
      ev.kind = Event::Resume;
      ev.a = tid;
      ev.gen = th.gen;
      schedule(now + ticks, std::move(ev), ticks == 0 ? 1 : 0);
      return false;
    }
    case SOp::WaitEvent:
      if (tid == kNone) return noTiming("an event control");
      ++th.pc;
      th.state = ThreadState::Waiting;
      registerWait(tid, in.a);
      return false;
    case SOp::WaitCond:
      if (evalCond(in.b) == Bit::One) {
        ++th.pc;
        return true;
      }
      if (tid == kNone) return noTiming("a wait statement");
      th.state = ThreadState::Waiting;
      registerCondWait(tid, in.b);
      return false;
    case SOp::Trigger: {
      std::vector<ResolvedLval> r;
      resolveLval(in.a, r);
      ++th.pc;
      if (r.empty() || !r[0].valid) return true;
      const Object& o = objects[r[0].obj];
      if (o.kind != ObjKind::Event) return true;
      LogicVec& count = objVal(r[0].obj, r[0].elem);
      count = lv::add(count, LogicVec(32, 1));
      notify(r[0].obj);
      return true;
    }
    case SOp::CallTask: {
      const RoutineImg& r = routines[in.a];
      uint32_t nIn = extra[in.b];
      std::vector<Value> args(nIn);
      for (uint32_t i = 0; i < nIn; ++i) args[i] = eval(extra[in.b + 1 + 2 * i + 1]);
      if (th.calls.size() > 5000) {
        runTimeError(in.node, "task `" + r.name + "` recursed more than 5000 levels deep");
        finished = true;
        return false;
      }
      CallEntry ce;
      ce.code = th.code;
      ce.pc = th.pc + 1;
      ce.outputs = in.b + 1 + 2 * nIn;
      ce.routine = in.a;
      ce.pushedFrame = r.automatic;
      ScopeEntry se;
      se.scope = r.scope;
      se.isCall = true;
      se.callDepth = static_cast<uint32_t>(th.calls.size());
      se.loopDepth = static_cast<uint32_t>(th.loops.size());
      se.tempDepth = static_cast<uint32_t>(th.temps.size());
      se.frameDepth = static_cast<uint32_t>(th.frames.size());
      se.code = th.code;
      if (r.automatic) {
        auto f = std::make_shared<Frame>();
        f->routine = in.a;
        f->vals.resize(r.frameVals);
        f->reals.assign(r.frameReals, 0.0);
        for (uint32_t oid : r.autoObjects) {
          const Object& o = objects[oid];
          if (o.kind != ObjKind::Real)
            for (uint32_t k = 0; k < o.count; ++k) f->vals[img.slot[oid] + k] = LogicVec::filled(o.width, Bit::X);
        }
        th.frames.push_back(std::move(f));
      }
      for (uint32_t i = 0; i < nIn; ++i) {
        const Object& p = objects[extra[in.b + 1 + 2 * i]];
        if (p.kind == ObjKind::Real) writeReal(extra[in.b + 1 + 2 * i], 0, args[i].isReal ? args[i].r : lv::toReal(args[i].v, true));
        else writeBits(extra[in.b + 1 + 2 * i], 0, 0, args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false), true);
      }
      th.calls.push_back(ce);
      th.scopes.push_back(se);
      th.code = r.code;
      th.pc = 0;
      return true;
    }
    case SOp::Return: {
      if (th.calls.empty()) {
        th.state = ThreadState::Done;
        return false;
      }
      CallEntry ce = th.calls.back();
      uint32_t nOut = extra[ce.outputs];
      std::vector<Value> outs(nOut);
      for (uint32_t i = 0; i < nOut; ++i) {
        uint32_t pid = extra[ce.outputs + 1 + 2 * i];
        if (objects[pid].kind == ObjKind::Real) outs[i].isReal = true, outs[i].r = objReal(pid, 0);
        else outs[i].v = objVal(pid, 0);
      }
      while (!th.scopes.empty()) {
        bool mine = th.scopes.back().isCall && th.scopes.back().callDepth == th.calls.size() - 1;
        th.scopes.pop_back();
        if (mine) break;
      }
      if (ce.pushedFrame && !th.frames.empty()) th.frames.pop_back();
      th.calls.pop_back();
      th.code = ce.code;
      th.pc = ce.pc;
      for (uint32_t i = 0; i < nOut; ++i) assign(extra[ce.outputs + 2 + 2 * i], outs[i]);
      return true;
    }
    case SOp::SysTask:
      execSysTask(in, &th);
      ++th.pc;
      return !finished;
    case SOp::Fork: {
      if (tid == kNone) return noTiming("a fork");
      uint32_t n = extra[in.a];
      th.joinCount = n;
      th.joinTarget = in.b;
      th.waitingJoin = true;
      th.state = ThreadState::Waiting;
      std::vector<ScopeEntry> inherited = th.scopes;
      for (ScopeEntry& s : inherited) s.inherited = true;
      std::vector<std::shared_ptr<Frame>> frames = th.frames;
      uint32_t code = th.code;
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t child = spawnThread(code, extra[in.a + 1 + i], in.scope);
        Thread& c = threads[child];
        c.parent = tid;
        c.frames = frames;
        c.scopes = inherited;
        ++c.gen;
        Event ev;
        ev.kind = Event::Resume;
        ev.a = child;
        ev.gen = c.gen;
        schedule(now, std::move(ev), 0);
      }
      return false;
    }
    case SOp::EndThread:
      if (tid == kNone) {
        th.state = ThreadState::Done;
        return false;
      }
      endThread(tid);
      return false;
    case SOp::ScopeEnter: {
      ScopeEntry se;
      se.scope = in.a;
      se.exit = in.b;
      se.callDepth = static_cast<uint32_t>(th.calls.size());
      se.loopDepth = static_cast<uint32_t>(th.loops.size());
      se.tempDepth = static_cast<uint32_t>(th.temps.size());
      se.frameDepth = static_cast<uint32_t>(th.frames.size());
      se.code = th.code;
      th.scopes.push_back(se);
      ++th.pc;
      return true;
    }
    case SOp::ScopeLeave:
      if (!th.scopes.empty()) th.scopes.pop_back();
      ++th.pc;
      return true;
    case SOp::Disable: {
      if (tid == kNone) {
        size_t at = th.scopes.size();
        for (size_t i = 0; i < th.scopes.size(); ++i)
          if (th.scopes[i].scope == in.a) {
            at = i;
            break;
          }
        if (at == th.scopes.size()) {
          ++th.pc;
          return true;
        }
        ScopeEntry entry = th.scopes[at];
        th.loops.resize(std::min<size_t>(th.loops.size(), entry.loopDepth));
        th.temps.resize(std::min<size_t>(th.temps.size(), entry.tempDepth));
        th.scopes.resize(at);
        th.pc = entry.exit;
        return true;
      }
      uint32_t codeBefore = th.code, pcBefore = th.pc;
      size_t scopesBefore = th.scopes.size();
      disableScope(in.a, tid);
      Thread& self = threads[tid];
      if (self.state == ThreadState::Done) return false;
      if (self.code == codeBefore && self.pc == pcBefore && self.scopes.size() == scopesBefore) ++self.pc;
      return true;
    }
    case SOp::ProcAssign:
    case SOp::Force:
      startOverride(in, in.op == SOp::Force);
      ++th.pc;
      return true;
    case SOp::Deassign:
    case SOp::Release:
      endOverride(in, in.op == SOp::Release);
      ++th.pc;
      return true;
    case SOp::Error:
      runTimeError(in.node, img.messages[in.a]);
      ++th.pc;
      return true;
  }
  return false;
}

// Runs the thread's code from th.pc until it stops: its compiled body, else `step`.
// Returns 0 when the thread stopped, 2 when a statement left the budget spent
// (statements > stepBudget), as Sim::runThread checks after every statement.
int Rt::runCode(Thread& th) {
  for (;;) {
    vd_code_fn fn = prog && th.code < prog->numCodes ? prog->codes[th.code] : nullptr;
    if (fn) {
      int32_t st = fn(&hot, &th);
      if (st == 1) continue;
      return st;
    }
    // A function body stops when the run is over (Sim::callFunction's loop).
    if (th.tid == kNone && (finished || th.state != ThreadState::Ready)) return 0;
    if (!step(th, th.tid)) return 0;
    if (statements > stepBudget) return 2;
  }
}

void Rt::runThread(uint32_t tid) {
  Thread& th = threads[tid];
  if (th.detached) {
    if (--th.nbaRepeat > 0) {
      th.state = ThreadState::Waiting;
      registerWait(tid, th.nbaEvent);
      return;
    }
    scheduleNba(th.nbaParts, th.nbaValue, th.nbaReal, now);
    endThread(tid);
    return;
  }
  curThread = tid;
  curFrames = &th.frames;
  th.state = ThreadState::Ready;
  int st = runCode(th);
  Thread& t = threads[tid];
  if (st == 2) {
    noProgress(codes[t.code].ins[std::min<size_t>(t.pc, codes[t.code].ins.size() - 1)].node);
    exitCode = 3;
    finished = true;
  }
  curThread = kNone;
  curFrames = nullptr;
}

// ---- nets and drivers --------------------------------------------------------------------------------
namespace {
sim::NetKind netKind(NetType t) {
  switch (t) {
    case NetType::Tri: return sim::NetKind::Tri;
    case NetType::Tri0: return sim::NetKind::Tri0;
    case NetType::Tri1: return sim::NetKind::Tri1;
    case NetType::Wand: return sim::NetKind::Wand;
    case NetType::Triand: return sim::NetKind::Triand;
    case NetType::Wor: return sim::NetKind::Wor;
    case NetType::Trior: return sim::NetKind::Trior;
    case NetType::Trireg: return sim::NetKind::Trireg;
    case NetType::Supply0: return sim::NetKind::Supply0;
    case NetType::Supply1: return sim::NetKind::Supply1;
    case NetType::Uwire: return sim::NetKind::Uwire;
    default: return sim::NetKind::Wire;
  }
}
}  // namespace

std::vector<sim::SRange> Rt::ownRanges(uint32_t obj, uint32_t elem) {
  const Object& o = objects[obj];
  if (objDrivers.size() <= obj) objDrivers.resize(objects.size());
  std::vector<std::vector<sim::SRange>> bits(o.width);
  for (uint32_t d : objDrivers[obj]) {
    const Driver& dr = drivers[d];
    if (dr.elem != elem) continue;
    for (uint32_t i = 0; i < dr.width; ++i) {
      int64_t at = int64_t(dr.lo) + i;
      if (at < 0 || at >= int64_t(o.width)) continue;
      bits[static_cast<size_t>(at)].push_back(dr.strength.empty() ? sim::rangeOf(dr.value.bit(i), dr.str0, dr.str1) : sim::unpackRange(dr.strength[i]));
    }
  }
  std::vector<sim::SRange> out(o.width);
  sim::NetKind k = netKind(o.net);
  for (uint32_t i = 0; i < o.width; ++i) out[i] = sim::resolveBit(bits[i], k == sim::NetKind::Trireg ? sim::NetKind::Wire : k, Bit::X, 0);
  return out;
}

bool Rt::delayNetUpdate(uint32_t obj, uint32_t elem, const LogicVec& nv) {
  auto it = img.netDelays.find(obj);
  if (it == img.netDelays.end() || elaborating) return false;
  const NetDelayRt& d = it->second;
  NetPending& p = netPending[(uint64_t(obj) << 32) | elem];
  const LogicVec& cur = objVal(obj, elem);
  if (p.active && p.target == nv) return true;
  if (nv == cur) {
    if (p.active) ++p.gen, p.active = false;
    return true;
  }
  uint64_t t = pickDelay(d.delay, d.n, d.scope, cur.bit(0), nv.bit(0), cur.width() > 1, &cur, &nv);
  ++p.gen;
  p.active = true;
  p.target = nv;
  Event ev;
  ev.kind = Event::NetUpdate;
  ev.a = obj;
  ev.b = elem;
  ev.gen = p.gen;
  ev.value = nv;
  schedule(now + t, std::move(ev), 0);
  return true;
}

void Rt::resolveNet(uint32_t obj, uint32_t elem) {
  obj = rep(obj);
  const Object& o = objects[obj];
  if (o.kind != ObjKind::Net) return;
  if (obj < objSwitches.size() && !objSwitches[obj].empty()) {
    solveSwitchGroup(obj, elem);
    return;
  }
  if (objDrivers.size() <= obj) objDrivers.resize(objects.size());
  const std::vector<uint32_t>& list = objDrivers[obj];
  bool plain = o.net == NetType::Wire || o.net == NetType::Tri || o.net == NetType::Uwire || o.net == NetType::None;
  size_t mine = 0;
  for (uint32_t d : list) {
    const Driver& dr = drivers[d];
    if (dr.elem != elem) continue;
    ++mine;
    plain = plain && dr.str0 == 6 && dr.str1 == 6 && dr.strength.empty();
  }
  LogicVec nv = LogicVec::filled(o.width, Bit::Z);
  uint64_t key = (uint64_t(obj) << 32) | elem;
  bool strengthOnly = false;
  if (plain) {
    strengthOnly = netStrength.erase(key) > 0;
    for (uint32_t d : list) {
      const Driver& dr = drivers[d];
      if (dr.elem != elem) continue;
      if (mine == 1) {
        lv::assignPart(nv, dr.lo, dr.value);
        continue;
      }
      for (uint32_t i = 0; i < dr.width; ++i) {
        int64_t at = int64_t(dr.lo) + i;
        if (at < 0 || at >= int64_t(o.width)) continue;
        nv.setBit(static_cast<uint32_t>(at), sim::resolveWire(nv.bit(static_cast<uint32_t>(at)), dr.value.bit(i)));
      }
    }
  } else {
    std::vector<sim::SRange> own = ownRanges(obj, elem);
    const LogicVec& old = objVal(obj, elem);
    std::vector<uint8_t> packed(o.width);
    for (uint32_t i = 0; i < o.width; ++i) {
      sim::SRange r = own[i];
      if (o.net == NetType::Trireg && r.lo == 0 && r.hi == 0) r = sim::resolveBit({}, sim::NetKind::Trireg, old.bit(i), o.chargeStrength);
      nv.setBit(i, sim::valueOf(r));
      packed[i] = sim::packRange(r);
    }
    auto it = netStrength.find(key);
    strengthOnly = it == netStrength.end() || it->second != packed;
    netStrength[key] = std::move(packed);
  }
  if (!objOverrides.empty()) applyNetForces(obj, elem, nv);
  if (!img.netDelays.empty() && delayNetUpdate(obj, elem, nv)) return;
  LogicVec& cur = objVal(obj, elem);
  if (cur == nv) {
    if (strengthOnly) strengthChanged(obj);
    return;
  }
  cur = std::move(nv);
  changed(obj);
}

uint64_t Rt::pickDelay(const uint32_t delay[3], uint8_t n, uint32_t scope, Bit, Bit to, bool vectorRule, const LogicVec* fromV, const LogicVec* toV) {
  if (n == 0) return 0;
  uint64_t d1 = delayOf(delay[0], scope);
  if (n == 1) return d1;
  uint64_t d2 = delayOf(delay[1], scope);
  uint64_t d3 = n >= 3 ? delayOf(delay[2], scope) : std::min(d1, d2);
  if (vectorRule && toV) {
    bool toZ = true;
    for (uint32_t i = 0; i < toV->width() && toZ; ++i) toZ = toV->bit(i) == Bit::Z;
    if (toZ) return d3;
    if (toV->isZero() && fromV && !fromV->isZero()) return d2;
    return d1;
  }
  switch (to) {
    case Bit::One: return d1;
    case Bit::Zero: return d2;
    case Bit::Z: return d3;
    default: return std::min({d1, d2, d3});
  }
}

void Rt::evalAssign(uint32_t id) {
  ContAssign& a = assigns[id];
  a.pending = false;
  curScope = a.scope;
  curFrames = nullptr;
  LogicVec v = evalNarrowCompiled(a.expr);
  uint32_t width = lvals[a.lval].width;
  if (v.width() != width) v = lv::resize(v, width, false);
  if (a.pathOut != kNone && a.delays == 0 && !portPaths.empty()) {
    LogicVec from = a.hasLast ? a.last : LogicVec::filled(width, Bit::X);
    uint64_t at = now;
    if (a.hasLast && a.last == v) return;
    if (pathDelay(a.pathOut, from, v, at) && at > now) {
      a.last = v;
      a.hasLast = true;
      ++a.generation;
      Event ev;
      ev.kind = Event::DriveAssign;
      ev.a = id;
      ev.gen = a.generation;
      ev.value = std::move(v);
      schedule(at, std::move(ev), 0);
      return;
    }
    a.last = v;
    a.hasLast = true;
    ++a.generation;
    driveAssign(id, v);
    return;
  }
  if (a.delays == 0) {
    driveAssign(id, v);
    return;
  }
  if (a.hasLast && a.last == v) return;
  LogicVec from = a.hasLast ? a.last : LogicVec::filled(width, Bit::X);
  uint64_t d = pickDelay(a.delay, a.delays, a.scope, from.bit(0), v.bit(0), width > 1, &from, &v);
  a.last = v;
  a.hasLast = true;
  ++a.generation;
  Event ev;
  ev.kind = Event::DriveAssign;
  ev.a = id;
  ev.gen = a.generation;
  ev.value = std::move(v);
  schedule(now + d, std::move(ev), 0);
}

void Rt::driveAssign(uint32_t id, const LogicVec& v) {
  const ContAssign& a = assigns[id];
  int64_t pos = lvals[a.lval].width;
  std::vector<std::pair<uint32_t, uint32_t>> touched;
  for (uint32_t d : a.drivers) {
    Driver& dr = drivers[d];
    pos -= dr.width;
    if (dr.obj == kNone) continue;
    LogicVec slice = a.drivers.size() == 1 && v.width() == dr.width ? v : lv::select(v, pos, dr.width);
    if (slice == dr.value) continue;
    dr.value = std::move(slice);
    touched.emplace_back(dr.obj, dr.elem);
  }
  for (auto& [obj, elem] : touched) resolveNet(obj, elem);
}

Bit Rt::gateValue(Gate& g) {
  if (g.kind == GateKind::Udp) {
    const sim::UdpTable& t = udpTables[g.udp];
    std::vector<Bit> cur(g.inputs.size());
    for (size_t i = 0; i < g.inputs.size(); ++i) cur[i] = evalVec(g.inputs[i]).bit(0);
    if (!t.sequential()) {
      g.lastInputs = cur;
      g.udpState = t.evalComb(cur);
      return g.udpState;
    }
    std::vector<Bit> seen = g.lastInputs;
    for (size_t i = 0; i < cur.size(); ++i) {
      Bit was = seen[i];
      auto norm = [](Bit b) { return b == Bit::Z ? Bit::X : b; };
      if (norm(was) == norm(cur[i])) {
        seen[i] = cur[i];
        continue;
      }
      seen[i] = cur[i];
      g.udpState = t.evalSeq(seen, g.udpState, static_cast<int>(i), was);
    }
    g.lastInputs = std::move(seen);
    return g.udpState;
  }
  auto in = [&](size_t i) {
    Bit b = evalVec(g.inputs[i]).bit(0);
    return b == Bit::Z ? Bit::X : b;
  };
  switch (g.kind) {
    case GateKind::And:
    case GateKind::Nand: {
      Bit r = Bit::One;
      for (size_t i = 0; i < g.inputs.size(); ++i) r = lv::logAnd(r, in(i));
      return g.kind == GateKind::And ? r : lv::invert(r);
    }
    case GateKind::Or:
    case GateKind::Nor: {
      Bit r = Bit::Zero;
      for (size_t i = 0; i < g.inputs.size(); ++i) r = lv::logOr(r, in(i));
      return g.kind == GateKind::Or ? r : lv::invert(r);
    }
    case GateKind::Xor:
    case GateKind::Xnor: {
      Bit r = Bit::Zero;
      for (size_t i = 0; i < g.inputs.size(); ++i) {
        Bit b = in(i);
        r = (r == Bit::X || b == Bit::X) ? Bit::X : (r == b ? Bit::Zero : Bit::One);
      }
      return g.kind == GateKind::Xor ? r : lv::invert(r);
    }
    case GateKind::Buf: return in(0);
    case GateKind::Not: return lv::invert(in(0));
    case GateKind::Bufif0:
    case GateKind::Bufif1:
    case GateKind::Notif0:
    case GateKind::Notif1: {
      Bit data = in(0), ctl = in(1);
      bool activeHigh = g.kind == GateKind::Bufif1 || g.kind == GateKind::Notif1;
      bool invert = g.kind == GateKind::Notif0 || g.kind == GateKind::Notif1;
      if (ctl == Bit::X) return Bit::X;
      bool on = (ctl == Bit::One) == activeHigh;
      if (!on) return Bit::Z;
      return invert ? lv::invert(data) : data;
    }
    case GateKind::Nmos:
    case GateKind::Rnmos:
    case GateKind::Pmos:
    case GateKind::Rpmos: {
      Bit data = evalVec(g.inputs[0]).bit(0), ctl = in(1);
      bool activeHigh = g.kind == GateKind::Nmos || g.kind == GateKind::Rnmos;
      if (ctl == Bit::X) return data == Bit::Z ? Bit::Z : Bit::X;
      return ((ctl == Bit::One) == activeHigh) ? data : Bit::Z;
    }
    case GateKind::Cmos:
    case GateKind::Rcmos: {
      Bit data = evalVec(g.inputs[0]).bit(0), n = in(1), p = in(2);
      if (n == Bit::One || p == Bit::Zero) return data;
      if (n == Bit::Zero && p == Bit::One) return Bit::Z;
      return data == Bit::Z ? Bit::Z : Bit::X;
    }
    case GateKind::Pullup: return Bit::One;
    case GateKind::Pulldown: return Bit::Zero;
    default: return Bit::X;
  }
}

sim::SRange Rt::exprStrength(uint32_t expr) {
  Bit v = evalVec(expr).bit(0);
  const Expr* e = &exprs[expr];
  int64_t bit = 0;
  if (e->op == EOp::PartSel && exprs[e->a].op == EOp::Read) bit = static_cast<int32_t>(e->b), e = &exprs[e->a];
  if (e->op == EOp::Read && objects[e->a].kind == ObjKind::Net) {
    auto it = netStrength.find(uint64_t(rep(e->a)) << 32);
    if (it != netStrength.end() && bit >= 0 && bit < int64_t(it->second.size())) return sim::unpackRange(it->second[static_cast<size_t>(bit)]);
  }
  return sim::rangeOf(v, 6, 6);
}

uint8_t Rt::mosStrength(const Gate& g, Bit out) {
  bool resistive = g.kind == GateKind::Rnmos || g.kind == GateKind::Rpmos || g.kind == GateKind::Rcmos;
  sim::SRange r = exprStrength(g.inputs[0]);
  if (out == Bit::Z) return sim::packRange(sim::SRange{0, 0});
  auto cut = [&](int8_t s) -> int8_t {
    int a = s < 0 ? -s : s;
    if (resistive) a = a == 7 || a == 6 ? 5 : a == 5 ? 3 : a == 4 || a == 3 ? 2 : a == 2 || a == 1 ? 1 : 0;
    else if (a == 7) a = 6;
    return static_cast<int8_t>(s < 0 ? -a : a);
  };
  r = sim::SRange{cut(r.lo), cut(r.hi)};
  Bit data = evalVec(g.inputs[0]).bit(0);
  if (out == Bit::X && data != Bit::X && data != Bit::Z) r = sim::SRange{std::min<int8_t>(r.lo, 0), std::max<int8_t>(r.hi, 0)};
  return sim::packRange(r);
}

void Rt::evalGate(uint32_t id) {
  Gate& g = gates[id];
  g.pending = false;
  curScope = g.scope;
  curFrames = nullptr;
  Bit v = gateValue(g);
  bool mos = g.kind == GateKind::Nmos || g.kind == GateKind::Pmos || g.kind == GateKind::Cmos || g.kind == GateKind::Rnmos || g.kind == GateKind::Rpmos ||
             g.kind == GateKind::Rcmos;
  if (mos) g.outStrength = mosStrength(g, v);
  if (g.delays == 0) {
    driveGate(id, v);
    return;
  }
  if (g.hasLast && g.state == v && (!mos || g.lastStrength == g.outStrength)) return;
  g.lastStrength = g.outStrength;
  uint64_t d = pickDelay(g.delay, g.delays, g.scope, g.state, v, false, nullptr, nullptr);
  g.state = v;
  g.hasLast = true;
  ++g.generation;
  Event ev;
  ev.kind = Event::DriveGate;
  ev.a = id;
  ev.gen = g.generation;
  ev.value = LogicVec::fromBit(v);
  schedule(now + d, std::move(ev), 0);
}

void Rt::driveGate(uint32_t id, Bit v) {
  const Gate& g = gates[id];
  std::vector<std::pair<uint32_t, uint32_t>> touched;
  for (uint32_t d : g.outDrivers) {
    Driver& dr = drivers[d];
    if (dr.obj == kNone) continue;
    LogicVec nv = LogicVec::fromBit(v);
    bool strengthChanged = false;
    if (g.outStrength != 0xFF) {
      strengthChanged = dr.strength.size() != 1 || dr.strength[0] != g.outStrength;
      dr.strength.assign(1, g.outStrength);
    }
    if (nv == dr.value && !strengthChanged) continue;
    dr.value = std::move(nv);
    touched.emplace_back(dr.obj, dr.elem);
  }
  for (auto& [obj, elem] : touched) resolveNet(obj, elem);
}

// ---- the main loop ------------------------------------------------------------------------------------
void Rt::execute(Event& ev) {
  switch (ev.kind) {
    case Event::Resume: {
      Thread& th = threads[ev.a];
      if (th.gen != ev.gen || th.state == ThreadState::Done) return;
      runThread(ev.a);
      return;
    }
    case Event::EvalAssign: evalAssign(ev.a); return;
    case Event::EvalGate: evalGate(ev.a); return;
    case Event::DriveAssign:
      if (assigns[ev.a].generation == ev.gen) driveAssign(ev.a, ev.value);
      return;
    case Event::DriveGate:
      if (gates[ev.a].generation == ev.gen) driveGate(ev.a, ev.value.bit(0));
      return;
    case Event::Nba: writeBits(ev.a, ev.b, ev.lo, ev.value, true); return;
    case Event::NbaReal: writeReal(ev.a, ev.b, ev.real); return;
    case Event::Strobe: strobe(ev); return;
    case Event::Finish: finished = true; return;
    case Event::TimingTimer: timingTimer(ev.a, ev.gen); return;
    case Event::NetUpdate: {
      NetPending& p = netPending[(uint64_t(ev.a) << 32) | ev.b];
      if (p.gen != ev.gen || !p.active) return;
      p.active = false;
      LogicVec& cur = objVal(ev.a, ev.b);
      if (cur == ev.value) return;
      cur = ev.value;
      changed(ev.a);
      return;
    }
    case Event::OverrideEval: applyOverride(ev.a); return;
    case Event::PlaEval: plaEvaluate(plas[ev.a]); return;
    case Event::SwitchState:
      if (switches[ev.a].generation == ev.gen) applySwitchState(ev.a, static_cast<uint8_t>(ev.b));
      return;
  }
}

int Rt::run() {
  start();
  struct Client {
    Rt& s;
    void beginSlot(uint64_t t) {
      s.now = t;
      s.statements = 0;
      s.stepBudget = s.img.eventBudget;
    }
    void execute(Event& ev) {
      s.execute(ev);
      if (s.finished) s.sched.stop();
    }
    void endOfSlot() { s.checkMonitors(); }
  } client{*this};
  if (!finished) sched.run(client);
  if (finished) checkMonitors();
  flushFiles();
  return exitCode;
}

void Rt::start() {
  elaborating = false;
  watchers.resize(objects.size());
  objDrivers.resize(objects.size());
  stepBudget = img.eventBudget;
  for (uint32_t i = 0; i < objects.size(); ++i)
    if (!objects[i].isAuto) initObject(i);
  for (Gate& g : gates) {
    if (g.kind != GateKind::Udp || !udpTables[g.udp].sequential()) continue;
    g.state = g.udpState;
    g.hasLast = true;
    for (uint32_t d : g.outDrivers) drivers[d].value = LogicVec::fromBit(g.udpState);
  }
  elaborating = true;
  for (uint32_t i = 0; i < objects.size(); ++i) {
    const Object& o = objects[i];
    if (o.kind != ObjKind::Net || img.alias[i] != kNone) continue;
    bool special = o.net == NetType::Tri0 || o.net == NetType::Tri1 || o.net == NetType::Supply0 || o.net == NetType::Supply1 || o.net == NetType::Trireg;
    if (objDrivers[i].empty() && !special) continue;
    if (o.net == NetType::Trireg && objDrivers[i].empty()) {
      for (uint32_t e = 0; e < o.count; ++e) objVal(i, e) = LogicVec::filled(o.width, Bit::X);
      continue;
    }
    for (uint32_t e = 0; e < o.count; ++e) resolveNet(i, e);
  }
  elaborating = false;

  for (uint32_t i = 0; i < assigns.size(); ++i) {
    assigns[i].pending = true;
    Event ev;
    ev.kind = Event::EvalAssign;
    ev.a = i;
    schedule(0, std::move(ev), 0);
  }
  for (uint32_t i = 0; i < gates.size(); ++i) {
    gates[i].pending = true;
    Event ev;
    ev.kind = Event::EvalGate;
    ev.a = i;
    schedule(0, std::move(ev), 0);
  }
  for (uint32_t i = 0; i < switches.size(); ++i)
    if (switches[i].ctl != kNone) switchControl(i);
  struct Settle {
    Rt& s;
    void beginSlot(uint64_t t) { s.now = t; }
    void execute(Event& ev) { s.execute(ev); }
    void endOfSlot() {}
  } settle{*this};
  if (img.settleFirst) sched.run(settle, 0);
  for (size_t p = 0; p < img.processCode.size(); ++p) {
    uint32_t t = spawnThread(img.processCode[p], 0, img.processScope[p]);
    ++threads[t].gen;
    Event ev;
    ev.kind = Event::Resume;
    ev.a = t;
    ev.gen = threads[t].gen;
    schedule(0, std::move(ev), 0);
  }
}

}  // namespace vams::vd
