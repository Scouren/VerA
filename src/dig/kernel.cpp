// The digital simulator's kernel: processes as resumable threads on the stratified event
// queue of IEEE 1364-2005 clause 11 (sim/scheduler.h), nets with their drivers (resolved
// by sim/net.h).
#include <algorithm>
#include <cmath>
#include <utility>

#include "vams/dig/kernel.h"
#include "vams/sim/transcript.h"

namespace vams::dig {

Kernel::Kernel(elab::Design& d, StringInterner& s, std::string& output)
    : elab::ExprEval(d), design(d), strings(s), out(output) {
  hot.kernel = this;
  fio.toStdout = [this](std::string_view text) {
    sim::toTranscript(out, text);
  };
}

Kernel::~Kernel() = default;

// A run-time error fails the run (exit 3, as a compiled program's), unless a VPI
// application took it: a cbError callback ran for it (IEEE 1364-2005 27.33.3).
void Kernel::runTimeError(uint32_t node, const std::string& what) {
  errorTaken = false;
  report(Severity::Error, node, what);
  if (errorTaken) {
    errorTaken = false;
    return;
  }
  if (exitCode == 0) exitCode = 3;
}

void Kernel::runTimeWarning(uint32_t node, const std::string& what) {
  report(Severity::Warning, node, what);
}

Value Kernel::vpiCallFunction(uint32_t) {
  return Value{};
}
void Kernel::vpiCallTask(const Instr&) {}

// ---- time ----------------------------------------------------------------------------------------
// A delay written in a module is in that module's time unit; the queue counts steps of the
// simulation precision (19.8). The value is rounded to the module's precision first.
uint64_t Kernel::delayTicks(double amount, uint32_t scope) const {
  if (!(amount > 0.0)) return 0;
  if (amount == kOneTick) return 1;
  const Scope& s = scopes[scope];
  double inPrec = std::round(amount * std::pow(10.0, s.timeUnit - s.timePrec));  // in units of the module's precision
  double ticks = inPrec * std::pow(10.0, s.timePrec - precision);
  if (ticks >= 18446744073709551615.0) return UINT64_MAX / 2;
  return static_cast<uint64_t>(std::llround(ticks));
}

uint64_t Kernel::delayOf(uint32_t expr, uint32_t scope) {
  if (exprs[expr].isReal()) return delayTicks(evalReal(expr), scope);
  return vecDelayTicks(evalVec(expr), exprs[expr].isSigned(), scope);
}

uint64_t Kernel::vecDelayTicks(LogicVec v, bool isSigned, uint32_t scope) {
  if (v.hasUnknown()) return 0;  // an unknown delay is no delay (9.7.1)
  // 9.7.1: a negative delay is read as a two's complement unsigned time (64 bits).
  if (isSigned && v.width() > 0 && v.msb() == Bit::One) v = lv::resize(v, std::max<uint32_t>(64, v.width()), true);
  return delayTicks(lv::toReal(v, false), scope);
}

// `#d`: the thread waits `ticks` and goes on at `nextPc` (#0: the inactive region, 11.3).
void Kernel::delayThread(Thread& th, uint32_t tid, uint64_t ticks, uint32_t nextPc) {
  th.pc = nextPc;
  th.state = ThreadState::Waiting;
  ++th.gen;
  if (segment_ && free_ && ticks) {  // it may be all there is to do: runThread
    sleep_ = ticks;
    return;
  }
  Event ev;
  ev.kind = Event::Resume;
  ev.a = tid;
  ev.gen = th.gen;
  schedule(now + ticks, std::move(ev), ticks == 0 ? 1 : 0);
}

// ---- threads ----------------------------------------------------------------------------------------
uint32_t Kernel::spawnThread(uint32_t code, uint32_t pc, uint32_t scope) {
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
  t.state = ThreadState::Waiting;
  return id;
}

void Kernel::wake(uint32_t tid) {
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

void Kernel::endThread(uint32_t tid) {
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
  th.parent = kNone32;
  th.frames.clear();
  th.scopes.clear();
  th.calls.clear();
  freeThreads.push_back(tid);
  if (parent != kNone32) {
    Thread& p = threads[parent];
    if (p.waitingJoin && p.joinCount > 0 && --p.joinCount == 0) {
      p.waitingJoin = false;
      p.pc = p.joinTarget;
      wake(parent);
    }
  }
}

void Kernel::registerWait(uint32_t tid, uint32_t ecId) {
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
    w.fn = !w.isReal && program && w.expr < program->numExprs ? program->exprs[w.expr] : nullptr;
    if (!(w.frames.empty() && th.frames.empty())) w.frames = th.frames;
    if (w.edge != 4) {
      if (w.isReal)
        w.lastReal = evalReal(w.expr);
      else if (!compiledVec(w.expr, w.last))
        w.last = evalVec(w.expr);
      if (exprs[w.expr].op == EOp::ReadElem)
        w.lastIndex = eventIndex(w.expr);
      else if (w.lastIndex.width())
        w.lastIndex = LogicVec();
    }
    th.waiters.push_back(wid);
    for (uint32_t o : ec.deps[i]) watch(o, Watch{Watch::Waiter, wid, w.serial});
  }
  curFrames = saved;
}

void Kernel::registerCondWait(uint32_t tid, uint32_t cond) {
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
  w.fn = nullptr;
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

// The indices of a select of a named event array (empty for anything else), as one vector.
LogicVec Kernel::eventIndex(uint32_t expr) {
  const Expr& x = exprs[expr];
  if (x.op != EOp::ReadElem || objects[x.a].kind != ObjKind::Event) return LogicVec();
  std::vector<LogicVec> parts;
  for (uint32_t i = 0; i < extra[x.b]; ++i) parts.push_back(evalVec(extra[x.b + 1 + i]));
  return lv::concat(parts);
}

// An object a waiter depends on changed: does its event occur (9.7.2, Table 9-2)?
void Kernel::checkWaiter(uint32_t wid) {
  Waiter& w = waiters[wid];
  if (notifyFrame) {  // an automatic variable changed: in this waiter's activation?
    Frame* mine = nullptr;
    for (size_t i = w.frames.size(); i-- > 0 && !mine;)
      if (w.frames[i]->routine == notifyRoutine) mine = w.frames[i].get();
    if (mine != notifyFrame) return;
  }
  if (w.fn && (w.edge == 1 || w.edge == 2) &&
      w.last.width() != 0) {  // an edge of a compiled expression: bit 0 of its planes
    uint64_t v[2];
    hot.xid = w.expr;
    w.fn(&hot, v);
    Bit from = w.last.bit(0), to = static_cast<Bit>((v[0] & 1) | ((v[1] & 1) << 1));
    w.last.a()[0] = v[0];
    w.last.b()[0] = v[1];
    bool rising = (from == Bit::Zero && to != Bit::Zero) || (from != Bit::One && to == Bit::One);
    bool falling = (from == Bit::One && to != Bit::One) || (from != Bit::Zero && to == Bit::Zero);
    if (from == to) rising = falling = false;
    if ((from == Bit::X || from == Bit::Z) && (to == Bit::X || to == Bit::Z)) rising = falling = false;
    if (w.edge == 1 ? rising : falling) wake(w.thread);
    return;
  }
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
    LogicVec v;
    if (!compiledVec(w.expr, v)) v = evalVec(w.expr);
    if (w.edge == 0) {
      fire = !(v == w.last);
      // 9.7.3: @(arr[i]) waits on one element of a named event array; a change of i
      // selects another element, which is no event.
      if (exprs[w.expr].op == EOp::ReadElem && objects[exprs[w.expr].a].kind == ObjKind::Event) {
        LogicVec idx = eventIndex(w.expr);
        if (!(idx == w.lastIndex)) fire = false;
        w.lastIndex = std::move(idx);
      }
    } else {
      Bit from = w.last.bit(0), to = v.bit(0);
      bool rising = (from == Bit::Zero && to != Bit::Zero) || (from != Bit::One && to == Bit::One);
      bool falling = (from == Bit::One && to != Bit::One) || (from != Bit::Zero && to == Bit::Zero);
      if (from == to) rising = falling = false;
      // x <-> z is no edge.
      if ((from == Bit::X || from == Bit::Z) && (to == Bit::X || to == Bit::Z)) rising = falling = false;
      fire = w.edge == 1 ? rising : falling;
    }
    w.last = std::move(v);
  }
  curFrames = saved;
  if (fire) wake(w.thread);
}

// The strength of a net changed, its value not: only what reads strengths (MOS
// switches and switch groups passing them on) looks again.
void Kernel::strengthChanged(uint32_t obj) {
  obj = rep(obj);
  if (elaborating || obj >= watchers.size()) return;
  if (vpiWatching) vpiChanged(obj, kNone32);  // a callback with vpiStrengthVal sees this, too (27.33.1)
  for (const Watch& w : watchers[obj]) {
    if (w.kind == Watch::Assign && assigns[w.id].isPort) {  // it hands the strengths on
      Event ev;
      ev.kind = Event::EvalAssign;
      ev.a = w.id;
      schedule(now, std::move(ev), 0);
    }
    if (w.kind == Watch::Gate && !gates[w.id].pending) {
      gates[w.id].pending = true;
      Event ev;
      ev.kind = Event::EvalGate;
      ev.a = w.id;
      schedule(now, std::move(ev), 0);
    }
  }
}

// The value of `obj` (element `elem`, or kNone32: any; its bits `mask`) changed: whoever
// waits for it is told. First what the static schedule knows (dig/plan.h): the readers in the
// sweep are marked, the clocked processes and the others with an edge list are woken where
// their thread would have been: before every waiter registered after them.
void Kernel::notify(uint32_t obj, uint32_t elem, uint64_t mask) {
  obj = rep(obj);
  if (obj >= watchers.size() || cycle.touching) return;
  cycle.fresh = 0;
  if (cycle.active && cycle.captured[obj]) [[unlikely]]
    capturedWrite(obj, elem);
  const Plan::Sense *sense = nullptr, *senseEnd = nullptr;
  bool edges[3] = {true, false, false};  // any change, rising, falling
  if (plan.on) {
    markReaders(obj, elem, mask);
    sense = plan.senses.begin(obj), senseEnd = plan.senses.end(obj);
    if (cycle.still) senseEnd = sense;
    if (sense != senseEnd && objects[obj].kind != ObjKind::Real) {
      Bit from = static_cast<Bit>(planRun.last[obj]), to = objVal(obj, 0).bit(0);
      planRun.last[obj] = static_cast<uint8_t>(to);
      if (from != to && !((from == Bit::X || from == Bit::Z) && (to == Bit::X || to == Bit::Z))) {  // Table 9-2
        edges[1] = from == Bit::Zero || to == Bit::One;
        edges[2] = from == Bit::One || to == Bit::Zero;
      }
    }
  }
  auto fireBefore = [&](uint32_t serial) {  // the targets that began to wait before `serial`
    for (const Plan::Sense* s = sense; s != senseEnd; ++s)
      if (edges[s->edge] && planRun.serial[s->target] < serial) fire(s->target);
  };
  uint32_t fired = 0;
  bool stale = false;
  ++notifyDepth_;
  size_t n = watchers[obj].size();
  for (size_t i = 0; i < n; ++i) {
    Watch w = watchers[obj][i];
    switch (w.kind) {
      case Watch::Waiter:
        if (!waiters[w.id].live || waiters[w.id].serial != w.serial) {
          stale = true;
          break;
        }
        if (sense != senseEnd && w.serial > fired) fireBefore(fired = w.serial);
        checkWaiter(w.id);
        break;
      case Watch::Assign:
        if (w.id >= assignPending_.size()) assignPending_.resize(assigns.size(), 0);
        if (!assignPending_[w.id]) {
          assignPending_[w.id] = 1;
          Event ev;
          ev.kind = Event::EvalAssign;
          ev.a = w.id;
          schedule(now, std::move(ev), 0);
        }
        break;
      case Watch::Gate:
        if (gates[w.id].kind == GateKind::Udp && udps[gates[w.id].udp].table.sequential()) udpInputs(gates[w.id]);
        if (!gates[w.id].pending) {
          gates[w.id].pending = true;
          Event ev;
          ev.kind = Event::EvalGate;
          ev.a = w.id;
          schedule(now, std::move(ev), 0);
        }
        break;
      case Watch::Monitor: monitorTouched(w.id, w.serial); break;
      case Watch::Timing:
        if (!settled_) timingEvent(w.id);
        break;
      case Watch::Switch: switchControl(w.id); break;
      case Watch::Override:
        if (overrides[w.id].serial != w.serial)
          stale = true;
        else if (!std::exchange(overrides[w.id].pending, true))
          scheduleOverride(w.id, w.serial);
        break;
      case Watch::PathSource:
        if (!settled_) pathSourceChanged(w.id);
        break;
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
  if (sense != senseEnd) fireBefore(UINT32_MAX);
  // (Not under another notify: it may be in the middle of this list.)
  if (--notifyDepth_ == 0 && stale) dropStale(obj);
}

// disable <task or named block> (9.6.2): every thread executing inside it leaves it.
void Kernel::disableScope(uint32_t scope, uint32_t byThread) {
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
    if (byThread == kNone32 && t == curThread) {
      runTimeError(0, "a function disables `" + scopes[scope].path +
                          "`, inside which it was called: the statement that called it goes on");
      continue;
    }
    ScopeEntry entry = th.scopes[at];
    if (entry.inherited) {
      // Forked inside the scope: the thread ends with it. Its parent is inside too and is unwound itself.
      th.parent = kNone32;
      endThread(t);
      continue;
    }
    // Unwind to where the scope was entered.
    if (entry.isCall) {
      CallEntry ce = th.calls[entry.callDepth];
      th.calls.resize(entry.callDepth);
      th.code = ce.code;
      th.pc = ce.pc;  // after the task enable; output arguments keep their values (10.2.2... 9.6.2)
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
    if (t == byThread) continue;  // it is running: it simply goes on at the new pc
    if (th.state == ThreadState::Waiting)
      wake(t);  // drops its waits; a pending delay is outdated by the new generation
  }
}

// ---- executing statements ------------------------------------------------------------------------------
void Kernel::scheduleNba(const std::vector<Thread::NbaPart>& parts, const LogicVec& value, double real, uint64_t time) {
  // The rightmost target takes the least significant bits.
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

// One instruction. Returns false when the thread stops: suspended, ended, or the run is over.
bool Kernel::step(Thread& th, uint32_t tid) {
  if (th.pc >= codes[th.code].ins.size()) {
    th.state = ThreadState::Done;
    return false;
  }
  const Instr in = codes[th.code].ins[th.pc];  // a copy: compiling a function on demand can move the tables
  curScope = in.scope;
  ++statements;
  if (hot.stepping) {
    vpiStatement(th.code, th.pc, in.scope);
    curScope = in.scope;
  }
  auto noTiming = [&](const char* what) {
    runTimeError(in.node, std::string(what) + " in a function");
    th.state = ThreadState::Done;
    return false;
  };
  switch (in.op) {
    case SOp::Show:
      if (cycle.hide || cycle.dry) return ++th.pc, true;  // nobody dumps
      [[fallthrough]];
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
      for (const ResolvedLval& r : resolved)
        parts.push_back(Thread::NbaPart{r.obj, r.elem, r.lo, r.width, r.valid, r.isReal});
      LogicVec bits = v.isReal ? lv::fromReal(v.r, lvals[in.a].width) : v.v;
      double real = v.isReal ? v.r : lv::toReal(v.v, exprs[in.b].isSigned());
      ++th.pc;
      if (in.c == kNone32) {
        scheduleNba(parts, bits, real, now);
        return true;
      }
      uint32_t tk = extra[in.c + 1], a = extra[in.c + 2], b = extra[in.c + 3];
      if (tk == 1) {
        scheduleNba(parts, bits, real, now + delayOf(a, in.scope));
        return true;
      }
      // An event control: a detached thread waits for it, then schedules the update.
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
    case SOp::JumpIfNot: th.pc = evalCond(in.b) == Bit::One ? th.pc + 1 : in.a; return !finished;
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
      if (!evalInt(in.b, n) || n < 0) n = 0;  // x, z or negative: no iteration (9.6)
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
      if (tid == kNone32) return noTiming("a delay");
      delayThread(th, tid, delayOf(in.b, in.scope), th.pc + 1);
      return false;
    }
    case SOp::WaitEvent:
      if (tid == kNone32) return noTiming("an event control");
      ++th.pc;
      th.state = ThreadState::Waiting;
      registerWait(tid, in.a);
      return false;
    case SOp::WaitCond:
      if (evalCond(in.b) == Bit::One) {
        ++th.pc;
        return true;
      }
      if (tid == kNone32) return noTiming("a wait statement");
      th.state = ThreadState::Waiting;
      registerCondWait(tid, in.b);  // the pc stays: the condition is looked at again on wake-up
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
      changedIn(r[0].obj);
      return true;
    }
    case SOp::CallTask: {
      if (!rrt(in.a).compiled && !ensureCompiled(in.a, in.node)) return false;
      const Routine& r = routines[in.a];
      const RoutineRt& rt = rrt(in.a);
      uint32_t nIn = extra[in.b];
      std::vector<Value> args(nIn);
      for (uint32_t i = 0; i < nIn; ++i) args[i] = eval(extra[in.b + 1 + 2 * i + 1]);
      if (th.calls.size() > 5000) {
        runTimeError(in.node, "task `" + std::string(symText(r.name)) + "` recursed more than 5000 levels deep");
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
        f->vals.resize(rt.frameVals);
        f->reals.assign(rt.frameReals, 0.0);
        for (uint32_t oid : r.autoObjects) {
          const Object& o = objects[oid];
          if (o.kind != ObjKind::Real)
            for (uint32_t k = 0; k < o.count; ++k)
              f->vals[ort(oid).slot + k] = LogicVec::filled(
                  o.width, o.kind == ObjKind::Event ? Bit::Zero : Bit::X);  // an event counts its triggers from 0
        }
        if (vpiOn && !th.frames.empty()) f->caller = th.frames.back();
        th.frames.push_back(std::move(f));
      }
      for (uint32_t i = 0; i < nIn; ++i) {
        const Object& p = objects[extra[in.b + 1 + 2 * i]];
        if (p.kind == ObjKind::Real)
          writeReal(extra[in.b + 1 + 2 * i], 0, args[i].isReal ? args[i].r : lv::toReal(args[i].v, true));
        else
          writeBits(extra[in.b + 1 + 2 * i], 0, 0,
                    args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false), true);
      }
      th.calls.push_back(ce);
      th.scopes.push_back(se);
      th.code = rt.code;
      th.pc = 0;
      return true;
    }
    case SOp::Return: {
      if (th.calls.empty()) {  // the end of a function body
        th.state = ThreadState::Done;
        return false;
      }
      CallEntry ce = th.calls.back();
      // Outputs are read in the callee's context, written in the caller's (10.2.2).
      uint32_t nOut = extra[ce.outputs];
      std::vector<Value> outs(nOut);
      for (uint32_t i = 0; i < nOut; ++i) {
        uint32_t pid = extra[ce.outputs + 1 + 2 * i];
        if (objects[pid].kind == ObjKind::Real)
          outs[i].isReal = true, outs[i].r = objReal(pid, 0);
        else
          outs[i].v = objVal(pid, 0);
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
      if (!cycle.told) execSysTask(in, &th);
      ++th.pc;
      return !finished;
    case SOp::Fork: {
      if (tid == kNone32) return noTiming("a fork");
      uint32_t n = extra[in.a];
      th.joinCount = n;
      th.joinTarget = in.b;
      th.waitingJoin = true;
      th.state = ThreadState::Waiting;
      std::vector<ScopeEntry> inherited = th.scopes;
      for (ScopeEntry& s : inherited) s.inherited = true;
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t child = spawnThread(th.code, extra[in.a + 1 + i], in.scope);
        Thread& c = threads[child];
        c.parent = tid;
        c.frames = threads[tid].frames;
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
      if (tid == kNone32) {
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
      if (tid == kNone32) {
        // In a function: one of its own blocks is left; another block or task is disabled in the
        // threads that execute it (9.6.2), but not under the function itself.
        size_t at = th.scopes.size();
        for (size_t i = 0; i < th.scopes.size(); ++i)
          if (th.scopes[i].scope == in.a) {
            at = i;
            break;
          }
        if (at == th.scopes.size()) {
          disableScope(in.a, kNone32);
          if (vpiOn) vpiDisabled(in);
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
      if (vpiOn) vpiDisabled(in);
      Thread& self = threads[tid];
      if (self.state == ThreadState::Done) return false;
      if (self.code == codeBefore && self.pc == pcBefore && self.scopes.size() == scopesBefore)
        ++self.pc;  // it was not inside the scope
      return true;
    }
    case SOp::ProcAssign:
    case SOp::Force:
      startOverride(in, in.op == SOp::Force);
      if (vpiOn) vpiOverride(in);
      ++th.pc;
      return true;
    case SOp::Deassign:
    case SOp::Release:
      endOverride(in, in.op == SOp::Release);
      if (vpiOn) vpiOverride(in);
      ++th.pc;
      return true;
    case SOp::Error:
      runTimeError(in.node, messages[in.a]);
      ++th.pc;
      return true;
  }
  return false;
}

// Runs the thread's code from th.pc until it stops: its compiled body when the program has
// one, else `step`. 0: the thread stopped; 2: a statement left the budget spent
// (statements > stepBudget). A function body (tid kNone32) stops when the run is over.
int Kernel::runCode(Thread& th) {
  for (;;) {
    vd_code_fn fn = program && th.code < program->numCodes ? program->codes[th.code] : nullptr;
    if (fn) {
      int32_t st = fn(&hot, &th);
      if (st == 1) continue;
      return st;
    }
    if (th.tid == kNone32 && (finished || th.state != ThreadState::Ready)) return 0;
    if (!step(th, th.tid)) return 0;
    if (statements > stepBudget) return 2;
  }
}

// The value of an expression through the function the program has for it, if any.
bool Kernel::compiledVec(uint32_t expr, LogicVec& v) {
  if (!program || expr >= program->numExprs || !program->exprs[expr]) return false;
  uint64_t w[2];
  hot.xid = expr;
  program->exprs[expr](&hot, w);
  const uint32_t width = exprs[expr].width;
  if (v.width() != width) v = LogicVec(width);
  if (width) {
    v.a()[0] = w[0];
    v.b()[0] = w[1];
  }
  return true;
}

LogicVec Kernel::evalNarrow(uint32_t expr) {
  LogicVec v;
  if (compiledVec(expr, v)) return v;
  return evalVec(expr);
}

void Kernel::runThread(uint32_t tid) {
  if (Thread& th = threads[tid]; th.detached) {
    // A non-blocking assignment whose event occurred.
    if (--th.nbaRepeat > 0) {
      th.state = ThreadState::Waiting;
      registerWait(tid, th.nbaEvent);
      return;
    }
    scheduleNba(th.nbaParts, th.nbaValue, th.nbaReal, now);
    endThread(tid);
    return;
  }
  const bool fused = program && program->fusion;
  for (;;) {
    if (plan.delays.on && !settled_) enterSettled();
    if (fused && cycle.hide) {
      tid = fuse(tid);  // as far as that goes: it may be another thread that goes on, or none
      if (tid == kNone32) break;
    }
    Thread& th = threads[tid];
    curThread = tid;
    curFrames = &th.frames;
    th.state = ThreadState::Ready;
    th.tid = tid;
    segment_ = !vpiOn;
    const int status = runCode(th);
    segment_ = false;
    if (!direct_.empty() && !finished) runDirect();  // ($finish: nothing else runs)
    if (status == 2) {
      Thread& t = threads[tid];
      reportNoProgress(codes[t.code].ins[std::min<size_t>(t.pc, codes[t.code].ins.size() - 1)].node);
      exitCode = 3;
      finished = true;
    }
    const uint64_t ticks = std::exchange(sleep_, 0);
    if (!ticks) break;
    if (skipAhead(ticks)) {
      if (!fused || fuseBackoff_ > 64) beginQuiet();
      continue;
    }
    Event ev;
    ev.kind = Event::Resume;
    ev.a = tid;
    ev.gen = th.gen;
    schedule(now + ticks, std::move(ev), 0);
    break;
  }
  endQuiet();
  curThread = kNone32;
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

Kernel::DriverSpan Kernel::driversOf(uint32_t obj, uint32_t elem) {
  if (objDrivers.size() <= obj) objDrivers.resize(objects.size() > obj ? objects.size() : obj + 1);
  const std::vector<uint32_t>& all = objDrivers[obj];
  if (all.size() <= 8)
    return DriverSpan{all.data(), all.data() + all.size()};  // the callers skip other elements' drivers
  if (elemDriversOf_.size() <= obj) elemDriversOf_.resize(objDrivers.size(), 0);
  if (elemDriversOf_[obj] == 0) {
    elemDrivers_.emplace_back();
    elemDriversOf_[obj] = static_cast<uint32_t>(elemDrivers_.size());
  }
  ElemDrivers& index = elemDrivers_[elemDriversOf_[obj] - 1];
  if (index.builtFor != all.size()) {  // a counting sort of the drivers by element
    uint32_t count = std::max<uint32_t>(objects[obj].count, 1);
    for (uint32_t d : all) count = std::max(count, drivers[d].elem + 1);
    index.start.assign(size_t(count) + 1, 0);
    for (uint32_t d : all) ++index.start[drivers[d].elem + 1];
    for (uint32_t e = 0; e < count; ++e) index.start[e + 1] += index.start[e];
    index.list.resize(all.size());
    std::vector<uint32_t> at(index.start.begin(), index.start.end() - 1);
    for (uint32_t d : all) index.list[at[drivers[d].elem]++] = d;
    index.builtFor = all.size();
  }
  if (elem + 1 >= index.start.size()) return DriverSpan{nullptr, nullptr};
  return DriverSpan{index.list.data() + index.start[elem], index.list.data() + index.start[elem + 1]};
}

// A net's bits from its own drivers and its net type (4.6, 7.9 to 7.13), as strength ranges.
std::vector<sim::SRange> Kernel::ownRanges(uint32_t obj, uint32_t elem) {
  const Object& o = objects[obj];
  std::vector<std::vector<sim::SRange>> bits(o.width);
  for (uint32_t d : driversOf(obj, elem)) {
    const Driver& dr = drivers[d];
    if (dr.elem != elem) continue;
    for (uint32_t i = 0; i < dr.width; ++i) {
      int64_t at = int64_t(dr.lo) + i;
      if (at < 0 || at >= int64_t(o.width)) continue;
      bits[static_cast<size_t>(at)].push_back(dr.strength.empty() ? sim::rangeOf(dr.value.bit(i), dr.str0, dr.str1)
                                                                  : sim::unpackRange(dr.strength[i]));
    }
  }
  std::vector<sim::SRange> out(o.width);
  sim::NetKind k = netKind(o.net);
  for (uint32_t i = 0; i < o.width; ++i)  // a trireg keeps its charge only once nothing drives the node (the caller's)
    out[i] = sim::resolveBit(bits[i], k == sim::NetKind::Trireg ? sim::NetKind::Wire : k, Bit::X, 0);
  return out;
}

// A net with a delay: its new value is scheduled, inertially (7.14). True when it was
// (the caller does not write the value).
bool Kernel::delayNetUpdate(uint32_t obj, uint32_t elem, const LogicVec& nv) {
  auto it = netDelays.find(obj);
  if (it == netDelays.end() || elaborating || it->second.delay[0] == kNone32) return false;  // none: only a decay time
  const NetDelayRt& d = it->second;
  NetPending& p = netPending[(uint64_t(obj) << 32) | elem];
  const LogicVec& cur = objVal(obj, elem);
  if (p.active && p.target == nv) return true;
  if (nv == cur) {
    if (p.active) ++p.gen, p.active = false;
    return true;
  }
  uint8_t n = objects[obj].net == NetType::Trireg ? std::min<uint8_t>(d.n, 2)
                                                  : d.n;  // the third delay of a trireg is its decay time (7.14.2)
  uint64_t t = pickDelay(d.delay, n, d.scope, cur.bit(0), nv.bit(0), cur.width() > 1, &cur, &nv);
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

// 7.14.2: a trireg's third delay is its charge decay time: stored charge turns to x that
// long after the net stopped being driven, unless a driver returns first.
void Kernel::chargeState(uint32_t obj, uint32_t elem, bool storing) {
  auto nd = netDelays.find(obj);
  if (nd == netDelays.end() || nd->second.n < 3 || nd->second.delay[2] == kNone32 || elaborating) return;
  DecayState& st = decays[(uint64_t(obj) << 32) | elem];
  if (storing == st.storing) return;
  st.storing = storing;
  ++st.gen;
  if (!storing) return;
  uint32_t savedScope = curScope;
  curScope = nd->second.scope;
  uint64_t t = delayOf(nd->second.delay[2], nd->second.scope);
  curScope = savedScope;
  Event ev;
  ev.kind = Event::NetDecay;
  ev.a = obj;
  ev.b = elem;
  ev.gen = st.gen;
  schedule(now + t, std::move(ev), 0);
}

void Kernel::resolveNet(uint32_t obj, uint32_t elem) {
  obj = rep(obj);
  const Object& o = objects[obj];
  if (o.kind != ObjKind::Net) return;
  if (obj < objSwitches.size() && !objSwitches[obj].empty()) {
    solveSwitchGroup(obj, elem);
    return;
  }
  const DriverSpan list = driversOf(obj, elem);
  bool plain = o.net == NetType::Wire || o.net == NetType::Tri || o.net == NetType::Uwire || o.net == NetType::None;
  size_t mine = 0;
  const Driver* only = nullptr;
  for (uint32_t d : list) {
    const Driver& dr = drivers[d];
    if (dr.elem != elem) continue;
    ++mine;
    only = &dr;
    plain = plain && dr.str0 == 6 && dr.str1 == 6 && dr.strength.empty();
  }
  uint64_t key = (uint64_t(obj) << 32) | elem;
  // The common net: one strong driver of all its bits, nothing forced, no net delay. Its
  // value is the driver's, without building a resolved vector.
  if (plain && mine == 1 && only->lo == 0 && only->width == o.width && only->value.width() == o.width &&
      objOverrides.empty() && netDelays.empty()) {
    bool strengthOnly = !netStrength.empty() && netStrength.erase(key) > 0;
    LogicVec& cur = objVal(obj, elem);
    if (cur == only->value) {
      if (strengthOnly) strengthChanged(obj);
      return;
    }
    cur = only->value;
    changed(obj);
    return;
  }
  LogicVec nv = LogicVec::filled(o.width, Bit::Z);
  bool strengthOnly = false;
  if (plain) {
    strengthOnly = !netStrength.empty() && netStrength.erase(key) > 0;
    for (uint32_t d : list) {
      const Driver& dr = drivers[d];
      if (dr.elem != elem) continue;
      if (mine == 1) {
        lv::assignPart(nv, dr.lo, dr.value);
        continue;
      }
      // Several strong drivers: equal values stand, different ones are x; z yields (4.6.1).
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
    bool storing = false;
    const auto before = netStrength.find(key);
    for (uint32_t i = 0; i < o.width; ++i) {
      sim::SRange r = own[i];
      if (o.net == NetType::Trireg)
        r = sim::withCharge(r,
                            before != netStrength.end() && i < before->second.size()
                                ? sim::unpackRange(before->second[i])
                                : sim::rangeOf(old.bit(i), o.chargeStrength, o.chargeStrength),
                            o.chargeStrength);
      if (o.net == NetType::Trireg && r.lo == 0 && r.hi == 0) {
        r = sim::resolveBit({}, sim::NetKind::Trireg, old.bit(i), o.chargeStrength);
        storing = true;
      }
      nv.setBit(i, sim::valueOf(r));
      packed[i] = sim::packRange(r);
    }
    auto it = netStrength.find(key);
    strengthOnly = it == netStrength.end() || it->second != packed;
    netStrength[key] = std::move(packed);
    if (o.net == NetType::Trireg) chargeState(obj, elem, storing);
  }
  if (!objOverrides.empty()) applyNetForces(obj, elem, nv);
  if (!netDelays.empty() && delayNetUpdate(obj, elem, nv)) return;
  LogicVec& cur = objVal(obj, elem);
  if (cur == nv) {
    if (strengthOnly) strengthChanged(obj);
    return;
  }
  cur = std::move(nv);
  changed(obj);
}

// 6.1.3, 7.14: which of the rise, fall and turn-off delays a change takes.
uint64_t Kernel::pickDelay(const uint32_t delay[3], uint8_t n, uint32_t scope, Bit from, Bit to, bool vectorRule,
                           const LogicVec* fromV, const LogicVec* toV) {
  if (n == 0) return 0;
  uint64_t d1 = delayOf(delay[0], scope);
  if (n == 1) return d1;
  uint64_t d2 = delayOf(delay[1], scope);
  uint64_t d3 = n >= 3 ? delayOf(delay[2], scope) : std::min(d1, d2);
  if (vectorRule && toV) {
    // A vector: to zero from nonzero is a fall, to all z a turn-off, anything else a rise.
    bool toZ = true;
    for (uint32_t i = 0; i < toV->width() && toZ; ++i) toZ = toV->bit(i) == Bit::Z;
    if (toZ) return d3;
    if (toV->isZero() && fromV && !fromV->isZero()) return d2;
    return d1;
  }
  (void)from;
  switch (to) {
    case Bit::One: return d1;
    case Bit::Zero: return d2;
    case Bit::Z: return d3;
    default: return std::min({d1, d2, d3});
  }
}

// The data-oriented path of a plain continuous assignment (FastAssign): the compiled
// expression's planes straight into the driver and the net's cell. What it does is what
// evalAssign, driveAssign and resolveNet do for such an assignment; anything that could
// make them differ (a force, a net delay, strengths, the VPI, a new driver) sends it back
// to the general path.
void Kernel::buildFastAssigns() {
  fastAssigns_.assign(assigns.size(), FastAssign{});
  if (!program) return;
  for (uint32_t id = 0; id < assigns.size(); ++id) {
    const ContAssign& a = assigns[id];
    // An output port connection is plain while no module path exists (evalAssign takes the path
    // branch only then).
    if (a.collapsed || a.delays != 0 || a.sdfDelay || (a.pathOut != kNone32 && !a.pathInside && !portPaths.empty()) ||
        a.isReal || a.drivers.size() != 1)
      continue;
    if (a.expr >= program->numExprs || !program->exprs[a.expr]) continue;
    const Driver& dr = drivers[a.drivers[0]];
    if (dr.obj == kNone32 || dr.lo != 0 || dr.str0 != 6 || dr.str1 != 6 || !dr.strength.empty()) continue;
    uint32_t obj = rep(dr.obj);
    if (obj != dr.obj) continue;
    const Object& o = objects[obj];
    bool plain = o.net == NetType::Wire || o.net == NetType::Tri || o.net == NetType::Uwire || o.net == NetType::None;
    if (o.kind != ObjKind::Net || !plain || o.width > 64 || o.width != dr.width || lvals[a.lval].width != o.width ||
        exprs[a.expr].width != o.width)
      continue;
    if (dr.value.width() != o.width || obj >= staticSlot_.size() || staticSlot_[obj] == kNone32 || dr.elem >= o.count)
      continue;
    if (obj < objSwitches.size() && !objSwitches[obj].empty()) continue;
    size_t mine = 0;
    for (uint32_t d : driversOf(obj, dr.elem))
      mine += drivers[d].elem == dr.elem;  // by element: a net array driven element by element is not quadratic
    if (mine != 1) continue;
    FastAssign& f = fastAssigns_[id];
    f.fn = program->exprs[a.expr];
    f.driver = a.drivers[0];
    f.net = obj;
    f.cell = staticSlot_[obj] + dr.elem;
    f.drivers = static_cast<uint32_t>(objDrivers[obj].size());
    f.scope = a.scope;
    f.expr = a.expr;
  }
}

bool Kernel::fastAssign(uint32_t id) {
  if (id >= fastAssigns_.size()) return false;
  const FastAssign& f = fastAssigns_[id];
  if (!f.fn || !objOverrides.empty() || !netDelays.empty() || !netStrength.empty() || vpiOn ||
      objDrivers[f.net].size() != f.drivers)
    return false;
  curScope = f.scope;
  curFrames = nullptr;
  uint64_t w[2];
  hot.xid = f.expr;
  f.fn(&hot, w);
  LogicVec& dv = drivers[f.driver].value;
  if (dv.a()[0] == w[0] && dv.b()[0] == w[1]) return true;  // driveAssign: the driver keeps its value
  dv.a()[0] = w[0];
  dv.b()[0] = w[1];
  LogicVec& cur = vals[f.cell];  // resolveNet: one strong driver of all bits
  if (cur.a()[0] == w[0] && cur.b()[0] == w[1]) return true;
  cur.a()[0] = w[0];
  cur.b()[0] = w[1];
  changed(f.net);
  return true;
}

void Kernel::evalAssign(uint32_t id) {
  if (id < assignPending_.size()) assignPending_[id] = 0;
  if (!accessAssignWatch.empty()) [[unlikely]]
    if (auto it = accessAssignWatch.find(id); it != accessAssignWatch.end()) bumpDriverUpdates(it->second);  // 9.22.5
  if (fastAssign(id)) return;
  ContAssign& a = assigns[id];
  a.pending = false;
  curScope = a.scope;
  curFrames = nullptr;
  LogicVec v;
  if (!compiledVec(a.expr, v)) v = evalVec(a.expr);  // the program's function for it, if it has one
  uint32_t width = lvals[a.lval].width;
  if (v.width() != width) v = lv::resize(v, width, false);
  if (pathDelayed(a)) {
    evalPath(id, v);
    return;
  }
  if (a.delays == 0 && !a.sdfDelay) {
    driveAssign(id, v);
    return;
  }
  if (a.sdfDelay) {
    evalLoad(id, v);
    return;
  }
  if (a.hasLast && a.last == v) return;  // already on its way, or already there
  LogicVec from = a.hasLast ? a.last : LogicVec::filled(width, Bit::X);
  uint64_t d = pickDelay(a.delay, a.delays, a.scope, from.bit(0), v.bit(0), width > 1, &from, &v);
  a.last = v;
  a.hasLast = true;
  ++a.generation;  // inertial: what was scheduled before is superseded
  Event ev;
  ev.kind = Event::DriveAssign;
  ev.a = id;
  ev.gen = a.generation;
  ev.value = std::move(v);
  schedule(now + d, std::move(ev), 0);
}

void Kernel::driveAssign(uint32_t id, const LogicVec& v) {
  ContAssign& a = assigns[id];
  if (plan.delays.on && plan.swept[id]) {
    movedAt_ = now;
    return driveUnit(a, v);
  }
  int64_t pos = lvals[a.lval].width;
  if (a.drivers.size() == 1) {  // one driver: no list of nets to collect
    Driver& dr = drivers[a.drivers[0]];
    if (dr.obj == kNone32) return;
    const bool strengths = a.isPort && passStrength(a.expr, v, pos - dr.width, dr);
    if (v.width() == dr.width) {
      if (v == dr.value && !strengths) return;
      dr.value = v;
    } else {
      LogicVec slice = lv::select(v, pos - dr.width, dr.width);
      if (slice == dr.value && !strengths) return;
      dr.value = std::move(slice);
    }
    resolveNet(dr.obj, dr.elem);
    return;
  }
  // Collect the nets first: resolving one can re-enter through notifications.
  std::vector<std::pair<uint32_t, uint32_t>> touched;
  for (uint32_t d : a.drivers) {
    Driver& dr = drivers[d];
    pos -= dr.width;
    if (dr.obj == kNone32) continue;
    LogicVec slice = lv::select(v, pos, dr.width);
    const bool strengths = a.isPort && passStrength(a.expr, v, pos, dr);
    if (slice == dr.value && !strengths) continue;
    dr.value = std::move(slice);
    touched.emplace_back(dr.obj, dr.elem);
  }
  for (auto& [obj, elem] : touched) resolveNet(obj, elem);
}

// A sequential UDP sees its input changes in the order they happen, each from the state the last
// one left (8.4: an entry has one edge): called at every change of an input, and in terminal
// order for inputs one write changes together.
void Kernel::udpInputs(Gate& g) {
  uint32_t scope = std::exchange(curScope, g.scope);
  auto frames = std::exchange(curFrames, nullptr);
  auto norm = [](Bit b) {
    return b == Bit::Z ? Bit::X : b;
  };
  for (size_t i = 0; i < g.inputs.size(); ++i) {
    Bit was = g.lastInputs[i], is = evalVec(g.inputs[i]).bit(0);
    g.lastInputs[i] = is;
    if (norm(was) != norm(is))
      g.udpState = udps[g.udp].table.evalSeq(g.lastInputs, g.udpState, static_cast<int>(i), was);
  }
  curScope = scope;
  curFrames = frames;
}

Bit Kernel::gateValue(Gate& g) {
  if (g.kind == GateKind::Udp) {
    // 8.6: a combinational UDP looks up its inputs, a sequential one steps from input change to input change.
    const sim::UdpTable& t = udps[g.udp].table;
    if (t.sequential()) {
      udpInputs(g);
    } else {
      std::vector<Bit> cur(g.inputs.size());
      for (size_t i = 0; i < g.inputs.size(); ++i) cur[i] = evalVec(g.inputs[i]).bit(0);
      g.udpState = t.evalComb(cur);
      g.lastInputs = std::move(cur);
    }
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

// The resolved strength of bit `bit` of an expression: of a net, of a select or a concatenation of
// nets. Null for anything else, and for a net whose drivers are all strong.
const uint8_t* Kernel::netBitStrength(uint32_t expr, int64_t bit) {
  if (netStrength.empty()) return nullptr;
  const Expr& e = exprs[expr];
  elab::I128 i = 0;
  switch (e.op) {
    case EOp::PartSel: return netBitStrength(e.a, bit + static_cast<int32_t>(e.b));
    case EOp::BitSel: return evalIndex(e.b, i) ? netBitStrength(e.a, elab::dimAt(extra, e.c).offset(i)) : nullptr;
    case EOp::Resize: return bit < int64_t(exprs[e.a].width) ? netBitStrength(e.a, bit) : nullptr;
    case EOp::Concat:
      for (uint32_t n = extra[e.a]; n-- > 0;) {
        uint32_t part = extra[e.a + 1 + n];
        if (bit < int64_t(exprs[part].width)) return netBitStrength(part, bit);
        bit -= exprs[part].width;
      }
      return nullptr;
    case EOp::Read:
    case EOp::ReadElem: {
      uint32_t elem = 0;
      if (objects[e.a].kind != ObjKind::Net || (e.op == EOp::ReadElem && !elemIndex(objects[e.a], e.b, elem)))
        return nullptr;
      auto it = netStrength.find((uint64_t(rep(e.a)) << 32) | elem);
      return it == netStrength.end() || bit < 0 || bit >= int64_t(it->second.size())
                 ? nullptr
                 : &it->second[static_cast<size_t>(bit)];
    }
    default: return nullptr;
  }
}

// A port connection does not reduce strengths (12.3.9.2): the driver behind it takes those of the
// nets it reads. `lo`: the driver's place in the value `v`. True when they changed.
bool Kernel::passStrength(uint32_t expr, const LogicVec& v, int64_t lo, Driver& dr) {
  if (netStrength.empty() && dr.strength.empty()) return false;
  std::vector<uint8_t> s;
  for (uint32_t i = 0; i < dr.width; ++i) {
    const uint8_t* from = netBitStrength(expr, lo + i);
    if (from && s.empty())
      for (uint32_t j = 0; j < dr.width; ++j)
        s.push_back(sim::packRange(sim::rangeOf(v.bit(static_cast<uint32_t>(lo + j)), 6, 6)));
    if (from && sim::valueOf(sim::unpackRange(*from)) == v.bit(static_cast<uint32_t>(lo + i)))
      s[i] = *from;  // else a delayed value: strong
  }
  if (s == dr.strength) return false;
  dr.strength = std::move(s);
  return true;
}

// The strength range of one bit an expression reads: a net's resolved strength, else a
// strong drive of its value.
sim::SRange Kernel::exprStrength(uint32_t expr) {
  if (const uint8_t* s = netBitStrength(expr)) return sim::unpackRange(*s);
  return sim::rangeOf(evalVec(expr).bit(0), 6, 6);
}

// MOS switches pass the strength of their data input (7.11): a supply strength becomes
// strong; a resistive one lowers it by Table 7-14. An x or z control gives a range
// that reaches high impedance (7.13).
uint8_t Kernel::mosStrength(const Gate& g, Bit out) {
  bool resistive = g.kind == GateKind::Rnmos || g.kind == GateKind::Rpmos || g.kind == GateKind::Rcmos;
  sim::SRange r = exprStrength(g.inputs[0]);
  if (out == Bit::Z) return sim::packRange(sim::SRange{0, 0});
  auto cut = [&](int8_t s) -> int8_t {
    int a = s < 0 ? -s : s;
    if (resistive)
      a = a == 7 || a == 6 ? 5 : a == 5 ? 3 : a == 4 || a == 3 ? 2 : a == 2 || a == 1 ? 1 : 0;
    else if (a == 7)
      a = 6;
    return static_cast<int8_t>(s < 0 ? -a : a);
  };
  r = sim::SRange{cut(r.lo), cut(r.hi)};
  // The control: unknown when the output is x while the data is known.
  Bit data = evalVec(g.inputs[0]).bit(0);
  if (out == Bit::X && data != Bit::X && data != Bit::Z)
    r = sim::SRange{std::min<int8_t>(r.lo, 0), std::max<int8_t>(r.hi, 0)};
  return sim::packRange(r);
}

void Kernel::evalGate(uint32_t id) {
  Gate& g = gates[id];
  g.pending = false;
  curScope = g.scope;
  curFrames = nullptr;
  Bit v = gateValue(g);
  bool mos = g.kind == GateKind::Nmos || g.kind == GateKind::Pmos || g.kind == GateKind::Cmos ||
             g.kind == GateKind::Rnmos || g.kind == GateKind::Rpmos || g.kind == GateKind::Rcmos;
  if (mos) g.outStrength = mosStrength(g, v);
  bool triState = g.kind == GateKind::Bufif0 || g.kind == GateKind::Bufif1 || g.kind == GateKind::Notif0 ||
                  g.kind == GateKind::Notif1;
  if (triState) {
    // 7.10.2 (Table 7-?): an unknown control with a known data value drives L or H, a range
    // from the gate's strength down to high impedance on one side only.
    g.outStrength = 0xFF;
    Bit data = evalVec(g.inputs[0]).bit(0), ctl = evalVec(g.inputs[1]).bit(0);
    if (g.kind == GateKind::Notif0 || g.kind == GateKind::Notif1) data = lv::invert(data);
    if (v == Bit::X && (ctl == Bit::X || ctl == Bit::Z) && (data == Bit::Zero || data == Bit::One))
      g.outStrength = sim::packRange(data == Bit::One ? sim::SRange{0, static_cast<int8_t>(g.str1)}
                                                      : sim::SRange{static_cast<int8_t>(-int(g.str0)), 0});
    mos = true;  // the strength is part of what changes
  }
  // A flip-flop from a library gives its new value after what its clock has woken with it: whoever takes the value at
  // the same clock takes the old one, in whatever order they stand (11.4.2 leaves it open).
  const bool behind = g.kind == GateKind::Udp && udps[g.udp].table.sequential();
  if (g.delays == 0 && !behind) {
    driveGate(id, v);
    return;
  }
  if (g.hasLast && g.state == v && (!mos || g.lastStrength == g.outStrength)) return;
  g.lastStrength = g.outStrength;
  uint64_t d = g.delays ? pickDelay(g.delay, g.delays, g.scope, g.state, v, false, nullptr, nullptr) : 0;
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

void Kernel::driveGate(uint32_t id, Bit v) {
  const Gate& g = gates[id];
  std::vector<std::pair<uint32_t, uint32_t>> touched;
  for (uint32_t d : g.outDrivers) {
    Driver& dr = drivers[d];
    if (dr.obj == kNone32) continue;
    LogicVec nv = LogicVec::fromBit(v);
    bool strengthChanged = false;
    if (g.outStrength != 0xFF) {
      strengthChanged = dr.strength.size() != 1 || dr.strength[0] != g.outStrength;
      dr.strength.assign(1, g.outStrength);
    } else if (!dr.strength.empty()) {  // back to the gate's own drive strengths
      dr.strength.clear();
      strengthChanged = true;
    }
    if (nv == dr.value && !strengthChanged) continue;
    dr.value = std::move(nv);
    touched.emplace_back(dr.obj, dr.elem);
  }
  for (auto& [obj, elem] : touched) resolveNet(obj, elem);
}

// ---- the main loop ------------------------------------------------------------------------------------
void Kernel::execute(Event& ev) {
  const bool reader = ev.kind == Event::Resume || ev.kind == Event::RunExact || ev.kind == Event::Strobe;
  // A thread finds the combinational logic settled: of the orders 11.4.2 allows, the one in
  // which nobody sees logic halfway (what somebody waits for goes step by step: Plan::queuedUnits).
  // So does a group whose clock comes from that logic (step_order.h).
  // (Not one that begins: `reg a = 0, b = 1; wire c = f(a);` with a function that reads `b` has both.)
  // Nor before the clocked processes of cells have begun to wait: `reg rn = 0;` resets them at time 0 over their ports.
  if (reader && planRun.sweepQueued && !(plan.delays.on && planRun.unarmed) &&
      !(plan.shorts && now == 0 && ev.kind == Event::Resume && threads[ev.a].pc == 0))
    sweepEvent();
  if (cycle.stale && !cycle.hide && ev.kind != Event::Cycle && ev.kind != Event::Sweep && ev.kind != Event::EvalUnit &&
      (ev.kind != Event::RunGroup || cycle.apart[ev.a]))
    settleForReaders();  // somebody may look (cycle.cpp)
  switch (ev.kind) {
    case Event::Resume: {
      Thread& th = threads[ev.a];
      if (th.gen != ev.gen || th.state == ThreadState::Done) return;  // disabled or re-woken since
      runThread(ev.a);
      return;
    }
    case Event::EvalAssign: evalAssign(ev.a); return;
    case Event::EvalGate: evalGate(ev.a); return;
    case Event::DriveAssign:
      if (assigns[ev.a].generation == ev.gen) driveAssign(ev.a, ev.value);
      return;
    case Event::DrivePath: drivePath(ev); return;
    case Event::DriveGate:
      if (gates[ev.a].generation == ev.gen) driveGate(ev.a, ev.value.bit(0));
      return;
    case Event::Nba: writeBits(ev.a, ev.b, ev.lo, ev.value, true); return;
    case Event::NbaReal: writeReal(ev.a, ev.b, ev.real); return;
    case Event::Strobe: strobe(ev); return;
    case Event::Finish: finished = true; return;
    case Event::TimingTimer:
      if (ev.b == 0 && ev.gen == timingChecks[ev.a].timerGen) {  // an event at the limit itself is in time (15.3.2):
                                                                 // the updates of this moment come first
        Event last = ev;
        last.b = 1;
        schedule(now, std::move(last), 2);
        return;
      }
      timingTimer(ev.a, ev.gen);
      return;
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
    case Event::TimingDelayed:
      timingTransition(ev.a, ev.b != 0, static_cast<Bit>(ev.lo / 4), static_cast<Bit>(ev.lo % 4), ev.width != 0);
      return;
    case Event::NetDecay: {
      auto it = decays.find((uint64_t(ev.a) << 32) | ev.b);
      if (it == decays.end() || it->second.gen != ev.gen || !it->second.storing) return;
      std::vector<sim::SRange> own = ownRanges(ev.a, ev.b);
      LogicVec nv = objVal(ev.a, ev.b);
      for (uint32_t i = 0; i < nv.width() && i < own.size(); ++i)
        if (own[i].lo == 0 && own[i].hi == 0) nv.setBit(i, Bit::X);
      LogicVec& cur = objVal(ev.a, ev.b);
      if (cur == nv) return;
      cur = std::move(nv);
      changed(ev.a);
      return;
    }
    case Event::OverrideEval: applyOverride(ev.a, ev.b); return;
    case Event::PlaEval: plaEvaluate(plas[ev.a]); return;
    case Event::SwitchState:
      if (switches[ev.a].generation == ev.gen) applySwitchState(ev.a, static_cast<uint8_t>(ev.b));
      return;
    case Event::VpiPut:
    case Event::VpiMarker:
      if (vpiOn) vpiExecute(ev);
      return;
    case Event::Sweep:
    case Event::EvalUnit:
    case Event::RunGroup:
    case Event::Cycle:
    case Event::RunMember:
    case Event::RunExact:
    case Event::Arm: planEvent(ev); return;
  }
}

// The running thread is all there is: time goes on to where it wakes up, in the same call.
bool Kernel::skipAhead(uint64_t ticks) {
  uint64_t next;
  if (finished || !sched.idleNow() || planRun.sweepQueued || monitor.active || !fmonitors.empty() ||
      !dumpsInPassing() || !dumpPorts.empty())
    return false;
  if (sched.nextAfterNow(next) && next <= now + ticks) return false;
  if (cycle.stale && !cycle.hide)
    settleForReaders();  // the thread goes on without an event: it may look (Kernel::execute)
  dumpStep();
  quiet_ = false;
  now += ticks;
  sched.advance(now);
  statements = 0;
  stepBudget = eventBudget;
  return true;
}

// What the scheduler asks in each time slot (event_queue.h). The two hooks of a mixed-signal run are empty in any
// other.
struct SlotClient {
  Kernel& s;
  void beginSlot(uint64_t t) {
    s.now = t;
    s.statements = 0;
    s.stepBudget = s.eventBudget;
    if (s.vpiOn) s.vpiBeginSlot();  // the VPI of a mixed-signal run (as run()'s)
    if (s.finished) s.sched.stop();
  }
  void execute(Event& ev) {
    s.execute(ev);
    if (s.finished) s.sched.stop();
  }
  bool readWrite() {
    bool ran = s.vpiOn && s.vpiReadWrite();
    if (s.finished) s.sched.stop();
    return ran;
  }
  bool explicitEvents() {  // Verilog-AMS 8.5.1 region 1b: the explicit D2A events of this cycle
    return s.explicitEvents && !s.finished && s.explicitEvents();
  }
  bool macroProcess() {  // Verilog-AMS 8.5.1 region 3b: the analog solve of a mixed-signal run
    bool ran = s.macroProcess && !s.finished && s.macroProcess();
    if (s.finished) s.sched.stop();
    return ran;
  }
  bool beforeNba() { return synch(false); }
  bool beforeReadOnly() { return synch(true); }
  bool synch(bool atEnd) {
    bool ran = s.vpiOn && s.vpiSynch(atEnd);
    if (s.finished) s.sched.stop();
    return ran;
  }
  void endOfSlot() {
    if (s.cycle.stale && !s.cycle.hide && (s.monitor.active || !s.fmonitors.empty())) s.settleForReaders();
    s.checkMonitors();
    if (s.vpiOn) s.vpiReadOnly();
    if (s.finished) s.sched.stop();
  }
};

// Every time slot up to `horizon`, without the VPI: a host steps the run (a mixed-signal
// run's digital half, a model of the device contract library).
void Kernel::runUntil(uint64_t horizon) {
  SlotClient client{*this};
  runsHere();
  if (!finished) sched.runUntil(client, horizon);
}

int Kernel::run() {
  start();
  SlotClient client{*this};
  free_ = !vpiOn;
  if (!finished) sched.run(client);
  free_ = false;
  // $finish ends the time step: what $monitor and the dump would have seen at its end
  // is still shown (17.1.3, 18.1).
  if (cycle.stale && !cycle.hide) settleForReaders();
  if (program && std::getenv("VAMSC_DIG_STATS"))
    std::fprintf(
        stderr,
        "digital run: components entered %llu times, %llu cycles one by one (%llu stopped at an x), %llu in windows\n",
        static_cast<unsigned long long>(cycle.entered), static_cast<unsigned long long>(cycle.single),
        static_cast<unsigned long long>(cycle.stopped), static_cast<unsigned long long>(cycle.windowed));
  if (finished && !reset.requested) checkMonitors();  // a reset ends $monitor at once (Annex C.7)
  if (vpiOn) vpiEndOfSimulation();
  flushFiles();
  return exitCode;
}

// The state before time 0 and the events of time 0. A mixed-signal run (src/mixed) calls
// this and then runs the scheduler itself, one time slot at a time.
void Kernel::start() {
  elaborating = false;
  if (!program) buildPlan();  // a program's image has it
  watchers.resize(objects.size());
  objDrivers.resize(objects.size());
  bindDriverAccess();  // Verilog-AMS 9.22 (driver_access.cpp): nothing without connect modules
  for (uint32_t i = 0; i < objects.size(); ++i)
    if (!ort(i).ready && !objects[i].isAuto) initObject(i);
  for (auto [o, bits] : plan.unseen)
    for (uint32_t e = 0; e < objects[o].count && objRt[o].slot != kNone32; ++e) {
      LogicVec& v = vals[objRt[o].slot + e];
      for (uint32_t i = 0; i < v.words(); ++i) v.a()[i] &= ~bits, v.b()[i] &= ~bits;
    }
  hot.vals = vals.data();
  hot.reals = reals.data();
  staticSlot_.assign(objects.size(), kNone32);
  for (uint32_t i = 0; i < objects.size(); ++i)
    if (ort(i).ready && !objects[i].isAuto && objects[i].kind != ObjKind::Real && objRt[i].slot != kNone32)
      staticSlot_[i] = objRt[i].slot;
  // A sequential UDP drives its initial value from the start, whatever its delay (8.5).
  for (Gate& g : gates) {
    if (g.kind != GateKind::Udp || !udps[g.udp].table.sequential()) continue;
    g.state = g.udpState;
    g.hasLast = true;
    for (uint32_t d : g.outDrivers) drivers[d].value = LogicVec::fromBit(g.udpState);
  }
  // Nets take their first value from their drivers (x until an update lands) and from
  // their type, without events: this is the state before time 0.
  elaborating = true;
  for (uint32_t i = 0; i < objects.size(); ++i) {
    const Object& o = objects[i];
    if (o.kind != ObjKind::Net || ort(i).alias != kNone32) continue;
    bool special = o.net == NetType::Tri0 || o.net == NetType::Tri1 || o.net == NetType::Supply0 ||
                   o.net == NetType::Supply1 || o.net == NetType::Trireg;
    if (objDrivers[i].empty() && !special) continue;
    if (o.net == NetType::Trireg && objDrivers[i].empty()) {
      for (uint32_t e = 0; e < o.count; ++e) objVal(i, e) = LogicVec::filled(o.width, Bit::X);
      continue;
    }
    for (uint32_t e = 0; e < o.count; ++e) resolveNet(i, e);
  }
  elaborating = false;
  buildFastAssigns();
  startPlan();

  if (vpiOn) vpiStartOfSimulation();
  // Time 0: every continuous assignment and primitive is evaluated, every process starts,
  // in source order.
  assignPending_.assign(assigns.size(), 0);
  for (uint32_t i = 0; i < assigns.size(); ++i) {
    if (assigns[i].collapsed || (plan.on && plan.swept[i]))
      continue;  // an input port collapsed onto its actual (Sim::collapseInputPorts), or a unit of the sweep
    assignPending_[i] = 1;
    Event ev;
    ev.kind = Event::EvalAssign;
    ev.a = i;
    schedule(0, std::move(ev), 0);
  }
  for (uint32_t u = 0; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && (!plan.units[u].proc || plan.units[u].id >= plan.made)) mark(u);
  startMade();
  for (uint32_t i = 0; i < gates.size(); ++i) {
    gates[i].pending = true;
    Event ev;
    ev.kind = Event::EvalGate;
    ev.a = i;
    schedule(0, std::move(ev), 0);
  }
  for (uint32_t i = 0; i < switches.size(); ++i)
    if (switches[i].ctl != kNone32) switchControl(i);
  // The continuous assignments and primitives settle at time 0 before the processes start
  // (the order of the two is the simulator's, 11.4.1).
  struct Settle {
    Kernel& s;
    void beginSlot(uint64_t t) {
      s.now = t;
      s.statements = 0;
      s.stepBudget = s.eventBudget;
    }
    void execute(Event& ev) { s.execute(ev); }
    void endOfSlot() {}
  } settle{*this};
  if (settleFirst) sched.run(settle, 0);
  for (uint32_t i = 0; i < processes.size() && i < plan.made; ++i) {
    auto [code, scope] = processes[i];
    if (plan.on && plan.mode[i] != Plan::Mode::Thread) {
      Event ev;
      ev.kind = Event::Arm;
      ev.a = i;
      schedule(0, std::move(ev), 0);
      continue;
    }
    uint32_t t = spawnThread(code, 0, scope);
    ++threads[t].gen;
    Event ev;
    ev.kind = Event::Resume;
    ev.a = t;
    ev.gen = threads[t].gen;
    schedule(0, std::move(ev), 0);
  }
}

}  // namespace vams::dig
