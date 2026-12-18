// The digital simulator's kernel: the stratified event queue of IEEE 1364-2005 clause 11,
// processes as resumable threads, nets with their drivers.
//
// One time slot holds four queues, emptied in this order (11.3, 11.4):
//   active      process resumptions, continuous-assignment and primitive evaluations,
//               driver updates; events run first in, first out
//   inactive    #0 resumptions: activated when the active queue is empty
//   non-blocking assignment updates: activated when both are empty
//   postponed   $strobe and $monitor, when nothing else is left at this time
// Then time advances to the next slot.
#include <algorithm>
#include <cmath>

#include "digital_sim.h"

namespace vams::dig {

void Sim::runTimeError(uint32_t node, const std::string& what) {
  if (node) diags.report(DiagId::RunError, span(node)).arg(what);
  else diags.report(DiagId::RunError).arg(what);
  if (exitCode == 0) exitCode = 3;
}

void Sim::runTimeWarning(uint32_t node, const std::string& what) {
  if (node) diags.report(DiagId::RunWarning, span(node)).arg(what);
  else diags.report(DiagId::RunWarning).arg(what);
}

void Sim::schedule(uint64_t time, Event ev, int region) {
  TimeSlot& slot = queue[time];
  (region == 0 ? slot.active : region == 1 ? slot.inactive : region == 2 ? slot.nba : slot.postponed).push_back(std::move(ev));
}

// ---- time ----------------------------------------------------------------------------------------
// A delay written in a module is in that module's time unit; the queue counts steps of the
// simulation precision (19.8). The value is rounded to the module's precision first.
uint64_t Sim::delayTicks(double amount, uint32_t scope) const {
  if (!(amount > 0.0)) return 0;
  const Scope& s = scopes[scope];
  double inPrec = std::round(amount * std::pow(10.0, s.timeUnit - s.timePrec));   // in units of the module's precision
  double ticks = inPrec * std::pow(10.0, s.timePrec - precision);
  if (ticks >= 18446744073709551615.0) return UINT64_MAX / 2;
  return static_cast<uint64_t>(std::llround(ticks));
}

uint64_t Sim::delayOf(uint32_t expr, uint32_t scope) {
  if (exprs[expr].isReal()) return delayTicks(evalReal(expr), scope);
  LogicVec v = evalVec(expr);
  if (v.hasUnknown()) return 0;   // an unknown delay is no delay (9.7.1)
  return delayTicks(lv::toReal(v, false), scope);
}

// ---- threads ----------------------------------------------------------------------------------------
uint32_t Sim::spawnThread(uint32_t code, uint32_t pc, uint32_t scope) {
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
  t.homeScope = scope;
  t.state = ThreadState::Waiting;
  return id;
}

void Sim::wake(uint32_t tid) {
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

void Sim::endThread(uint32_t tid) {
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

void Sim::registerWait(uint32_t tid, uint32_t ecId) {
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
      else w.last = evalVec(w.expr);
    }
    th.waiters.push_back(wid);
    for (uint32_t o : ec.deps[i]) watch(o, Watch{Watch::Waiter, wid, w.serial});
  }
  curFrames = saved;
}

void Sim::registerCondWait(uint32_t tid, uint32_t cond) {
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

// An object a waiter depends on changed: does its event occur (9.7.2, Table 9-2)?
void Sim::checkWaiter(uint32_t wid) {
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
    LogicVec v = evalVec(w.expr);
    if (w.edge == 0) {
      fire = !(v == w.last);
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

void Sim::notify(uint32_t obj) {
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
      case Watch::Monitor:
        monitorDirty = true;
        break;
    }
  }
  if (stale) {
    std::vector<Watch>& list = watchers[obj];
    list.erase(std::remove_if(list.begin(), list.end(),
                              [&](const Watch& w) { return w.kind == Watch::Waiter && (!waiters[w.id].live || waiters[w.id].serial != w.serial); }),
               list.end());
  }
}

// disable <task or named block> (9.6.2): every thread executing inside it leaves it.
void Sim::disableScope(uint32_t scope, uint32_t byThread) {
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
      th.pc = ce.pc;   // after the task enable; output arguments keep their values (10.2.2... 9.6.2)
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
    if (t == byThread) continue;   // it is running: it simply goes on at the new pc
    if (th.state == ThreadState::Waiting) wake(t);   // drops its waits; a pending delay is outdated by the new generation
  }
}

// ---- executing statements ------------------------------------------------------------------------------
void Sim::scheduleNba(const std::vector<Thread::NbaPart>& parts, const LogicVec& value, double real, uint64_t time) {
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
bool Sim::step(Thread& th, uint32_t tid) {
  if (th.pc >= codes[th.code].ins.size()) {
    th.state = ThreadState::Done;
    return false;
  }
  const Instr in = codes[th.code].ins[th.pc];   // a copy: compiling a function on demand can move the tables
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
      if (!evalInt(in.b, n) || n < 0) n = 0;   // x, z or negative: no iteration (9.6)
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
      uint64_t ticks = delayOf(in.b, in.scope);
      ++th.pc;
      th.state = ThreadState::Waiting;
      ++th.gen;
      Event ev;
      ev.kind = Event::Resume;
      ev.a = tid;
      ev.gen = th.gen;
      schedule(now + ticks, std::move(ev), ticks == 0 ? 1 : 0);   // #0: the inactive region (11.3)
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
      registerCondWait(tid, in.b);   // the pc stays: the condition is looked at again on wake-up
      return false;
    case SOp::Trigger: {
      std::vector<ResolvedLval> r;
      resolveLval(in.a, r);
      ++th.pc;
      if (r.empty() || !r[0].valid) return true;
      Object& o = objects[r[0].obj];
      if (o.kind != ObjKind::Event) return true;
      LogicVec& count = objVal(o, r[0].elem);
      count = lv::add(count, LogicVec(32, 1));
      notify(r[0].obj);
      return true;
    }
    case SOp::CallTask: {
      if (!routines[in.a].compiled) compileRoutine(in.a);
      const Routine& r = routines[in.a];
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
        f->vals.resize(r.frameVals);
        f->reals.assign(r.frameReals, 0.0);
        for (uint32_t oid : r.autoObjects) {
          const Object& o = objects[oid];
          if (o.kind != ObjKind::Real)
            for (uint32_t k = 0; k < o.count; ++k) f->vals[o.slot + k] = LogicVec::filled(o.width, Bit::X);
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
      if (th.calls.empty()) {   // the end of a function body
        th.state = ThreadState::Done;
        return false;
      }
      CallEntry ce = th.calls.back();
      // Outputs are read in the callee's context, written in the caller's (10.2.2).
      uint32_t nOut = extra[ce.outputs];
      std::vector<Value> outs(nOut);
      for (uint32_t i = 0; i < nOut; ++i) {
        const Object& p = objects[extra[ce.outputs + 1 + 2 * i]];
        if (p.kind == ObjKind::Real) outs[i].isReal = true, outs[i].r = objReal(p, 0);
        else outs[i].v = objVal(p, 0);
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
        // In a function: only its own blocks can be left (10.4.4).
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
      if (self.code == codeBefore && self.pc == pcBefore && self.scopes.size() == scopesBefore) ++self.pc;   // it was not inside the scope
      return true;
    }
    case SOp::ProcAssign:
    case SOp::Force: {
      // First cut: the value is assigned once; continuous re-evaluation is not modelled yet.
      Value v = eval(in.b);
      assign(in.a, v);
      ++th.pc;
      return true;
    }
    case SOp::Deassign:
    case SOp::Release:
      ++th.pc;
      return true;
    case SOp::Error:
      runTimeError(in.node, messages[in.a]);
      ++th.pc;
      return true;
  }
  return false;
}

void Sim::runThread(uint32_t tid) {
  Thread& th = threads[tid];
  if (th.detached) {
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
  curThread = tid;
  curFrames = &th.frames;
  th.state = ThreadState::Ready;
  while (step(th, tid)) {
    if (statements > stepBudget) {
      diags.report(DiagId::RunNoProgress, span(codes[th.code].ins[std::min<size_t>(th.pc, codes[th.code].ins.size() - 1)].node))
          .arg(static_cast<long long>(options.eventBudget))
          .arg(static_cast<long long>(now));
      exitCode = 3;
      finished = true;
      break;
    }
  }
  curThread = kNone32;
  curFrames = nullptr;
}

// ---- nets and drivers --------------------------------------------------------------------------------
namespace {
// A net bit as a range on the strength scale: -7 (supply 0) ... 0 (high impedance) ... +7 (supply 1).
struct SRange {
  int8_t lo = 0, hi = 0;
};
SRange rangeOf(Bit v, uint8_t s0, uint8_t s1) {
  switch (v) {
    case Bit::Zero: return SRange{static_cast<int8_t>(-int(s0)), static_cast<int8_t>(-int(s0))};
    case Bit::One: return SRange{static_cast<int8_t>(s1), static_cast<int8_t>(s1)};
    case Bit::Z: return SRange{0, 0};
    default: return SRange{static_cast<int8_t>(-int(s0)), static_cast<int8_t>(s1)};
  }
}
// 7.10 to 7.12: the stronger signal wins; equal strengths of opposite value give the range
// between them (x), or the wired-logic value on a wand / wor.
SRange combine(SRange a, SRange b, NetType type) {
  int lo = 8, hi = -8;
  auto add = [&](int p) {
    lo = std::min(lo, p);
    hi = std::max(hi, p);
  };
  for (int p = a.lo; p <= a.hi; ++p)
    for (int q = b.lo; q <= b.hi; ++q) {
      int ap = p < 0 ? -p : p, aq = q < 0 ? -q : q;
      if (ap > aq) add(p);
      else if (aq > ap) add(q);
      else if (p == q) add(p);
      else if (type == NetType::Wand || type == NetType::Triand) add(p < 0 ? p : q);
      else if (type == NetType::Wor || type == NetType::Trior) add(p > 0 ? p : q);
      else add(p), add(q);
    }
  return SRange{static_cast<int8_t>(lo), static_cast<int8_t>(hi)};
}
Bit valueOf(SRange r) {
  if (r.lo == 0 && r.hi == 0) return Bit::Z;
  if (r.hi < 0) return Bit::Zero;
  if (r.lo > 0) return Bit::One;
  return Bit::X;   // spans both sides, or reaches high impedance from one side (L, H)
}
uint8_t packRange(SRange r) { return static_cast<uint8_t>((r.lo + 7) | ((r.hi + 7) << 4)); }
SRange unpackRange(uint8_t b) { return SRange{static_cast<int8_t>(int(b & 15) - 7), static_cast<int8_t>(int(b >> 4) - 7)}; }
}  // namespace

void Sim::resolveNet(uint32_t obj, uint32_t elem) {
  obj = rep(obj);
  Object& o = objects[obj];
  if (o.kind != ObjKind::Net) return;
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
  if (plain) {
    netStrength.erase(key);
    if (mine == 1) {
      for (uint32_t d : list) {
        const Driver& dr = drivers[d];
        if (dr.elem == elem) lv::assignPart(nv, dr.lo, dr.value);
      }
    } else {
      // Several strong drivers: equal values stand, different ones are x; z yields (Table 4-2... 4.6.1).
      for (uint32_t d : list) {
        const Driver& dr = drivers[d];
        if (dr.elem != elem) continue;
        for (uint32_t i = 0; i < dr.width; ++i) {
          int64_t at = int64_t(dr.lo) + i;
          if (at < 0 || at >= int64_t(o.width)) continue;
          Bit cur = nv.bit(static_cast<uint32_t>(at)), v = dr.value.bit(i);
          Bit r = cur == Bit::Z ? v : v == Bit::Z ? cur : (cur == v && cur != Bit::X) ? cur : Bit::X;
          nv.setBit(static_cast<uint32_t>(at), r);
        }
      }
    }
  } else {
    std::vector<SRange> bits(o.width);
    for (uint32_t d : list) {
      const Driver& dr = drivers[d];
      if (dr.elem != elem) continue;
      for (uint32_t i = 0; i < dr.width; ++i) {
        int64_t at = int64_t(dr.lo) + i;
        if (at < 0 || at >= int64_t(o.width)) continue;
        SRange r = dr.strength.empty() ? rangeOf(dr.value.bit(i), dr.str0, dr.str1) : unpackRange(dr.strength[i]);
        bits[static_cast<size_t>(at)] = combine(bits[static_cast<size_t>(at)], r, o.net);
      }
    }
    const LogicVec& old = objVal(o, elem);
    std::vector<uint8_t> packed(o.width);
    for (uint32_t i = 0; i < o.width; ++i) {
      SRange r = bits[i];
      switch (o.net) {
        case NetType::Tri0:
          if (r.lo == 0 && r.hi == 0) r = SRange{-5, -5};
          break;
        case NetType::Tri1:
          if (r.lo == 0 && r.hi == 0) r = SRange{5, 5};
          break;
        case NetType::Supply0:
          r = combine(r, SRange{-7, -7}, NetType::Wire);
          break;
        case NetType::Supply1:
          r = combine(r, SRange{7, 7}, NetType::Wire);
          break;
        case NetType::Trireg:
          if (r.lo == 0 && r.hi == 0) {   // undriven: the charge keeps the last value (4.6.3)
            int8_t s = static_cast<int8_t>(o.chargeStrength ? o.chargeStrength : 2);
            Bit last = old.bit(i);
            r = last == Bit::Zero ? SRange{static_cast<int8_t>(-s), static_cast<int8_t>(-s)} : last == Bit::One ? SRange{s, s} : SRange{static_cast<int8_t>(-s), s};
          }
          break;
        default:
          break;
      }
      nv.setBit(i, valueOf(r));
      packed[i] = packRange(r);
    }
    netStrength[key] = std::move(packed);
  }
  LogicVec& cur = objVal(o, elem);
  if (cur == nv) return;
  cur = std::move(nv);
  changed(obj);
}

// 6.1.3, 7.14: which of the rise, fall and turn-off delays a change takes.
uint64_t Sim::pickDelay(const uint32_t delay[3], uint8_t n, uint32_t scope, Bit from, Bit to, bool vectorRule, const LogicVec* fromV, const LogicVec* toV) {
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

void Sim::evalAssign(uint32_t id) {
  ContAssign& a = assigns[id];
  a.pending = false;
  curScope = a.scope;
  curFrames = nullptr;
  LogicVec v = evalVec(a.expr);
  uint32_t width = lvals[a.lval].width;
  if (v.width() != width) v = lv::resize(v, width, false);
  if (a.delays == 0) {
    driveAssign(id, v);
    return;
  }
  if (a.hasLast && a.last == v) return;   // already on its way, or already there
  LogicVec from = a.hasLast ? a.last : LogicVec::filled(width, Bit::X);
  uint64_t d = pickDelay(a.delay, a.delays, a.scope, from.bit(0), v.bit(0), width > 1, &from, &v);
  a.last = v;
  a.hasLast = true;
  ++a.generation;   // inertial: what was scheduled before is superseded
  Event ev;
  ev.kind = Event::DriveAssign;
  ev.a = id;
  ev.gen = a.generation;
  ev.value = std::move(v);
  schedule(now + d, std::move(ev), 0);
}

void Sim::driveAssign(uint32_t id, const LogicVec& v) {
  const ContAssign& a = assigns[id];
  int64_t pos = lvals[a.lval].width;
  // Collect the nets first: resolving one can re-enter through notifications.
  std::vector<std::pair<uint32_t, uint32_t>> touched;
  for (uint32_t d : a.drivers) {
    Driver& dr = drivers[d];
    pos -= dr.width;
    if (dr.obj == kNone32) continue;
    LogicVec slice = a.drivers.size() == 1 && v.width() == dr.width ? v : lv::select(v, pos, dr.width);
    if (slice == dr.value) continue;
    dr.value = std::move(slice);
    touched.emplace_back(dr.obj, dr.elem);
  }
  for (auto& [obj, elem] : touched) resolveNet(obj, elem);
}

Bit Sim::gateValue(const Gate& g) {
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

void Sim::evalGate(uint32_t id) {
  Gate& g = gates[id];
  g.pending = false;
  curScope = g.scope;
  curFrames = nullptr;
  Bit v = gateValue(g);
  if (g.delays == 0) {
    driveGate(id, v);
    return;
  }
  if (g.hasLast && g.state == v) return;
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

void Sim::driveGate(uint32_t id, Bit v) {
  const Gate& g = gates[id];
  std::vector<std::pair<uint32_t, uint32_t>> touched;
  for (uint32_t d : g.outDrivers) {
    Driver& dr = drivers[d];
    if (dr.obj == kNone32) continue;
    LogicVec nv = LogicVec::fromBit(v);
    if (nv == dr.value) continue;
    dr.value = std::move(nv);
    touched.emplace_back(dr.obj, dr.elem);
  }
  for (auto& [obj, elem] : touched) resolveNet(obj, elem);
}

// ---- the main loop ------------------------------------------------------------------------------------
void Sim::execute(Event& ev) {
  switch (ev.kind) {
    case Event::Resume: {
      Thread& th = threads[ev.a];
      if (th.gen != ev.gen || th.state == ThreadState::Done) return;   // disabled or re-woken since
      runThread(ev.a);
      return;
    }
    case Event::EvalAssign:
      evalAssign(ev.a);
      return;
    case Event::EvalGate:
      evalGate(ev.a);
      return;
    case Event::DriveAssign:
      if (assigns[ev.a].generation == ev.gen) driveAssign(ev.a, ev.value);
      return;
    case Event::DriveGate:
      if (gates[ev.a].generation == ev.gen) driveGate(ev.a, ev.value.bit(0));
      return;
    case Event::Nba:
      writeBits(ev.a, ev.b, ev.lo, ev.value, true);
      return;
    case Event::NbaReal:
      writeReal(ev.a, ev.b, ev.real);
      return;
    case Event::Strobe:
      strobe(ev);
      return;
    case Event::Finish:
      finished = true;
      return;
  }
}

int Sim::run() {
  elaborating = false;
  watchers.resize(objects.size());
  objDrivers.resize(objects.size());
  for (Object& o : objects)
    if (!o.ready && !o.isAuto) initObject(o);
  // Nets take their first value from their drivers (x until an update lands) and from
  // their type, without events: this is the state before time 0.
  elaborating = true;
  for (uint32_t i = 0; i < objects.size(); ++i) {
    const Object& o = objects[i];
    if (o.kind != ObjKind::Net || o.alias != kNone32) continue;
    bool special = o.net == NetType::Tri0 || o.net == NetType::Tri1 || o.net == NetType::Supply0 || o.net == NetType::Supply1 || o.net == NetType::Trireg;
    if (objDrivers[i].empty() && !special) continue;
    if (o.net == NetType::Trireg && objDrivers[i].empty()) {
      for (uint32_t e = 0; e < o.count; ++e) objVal(o, e) = LogicVec::filled(o.width, Bit::X);
      continue;
    }
    for (uint32_t e = 0; e < o.count; ++e) resolveNet(i, e);
  }
  elaborating = false;

  // Time 0: every continuous assignment and primitive is evaluated, every process starts,
  // in source order.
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
  for (auto& [code, scope] : processes) {
    uint32_t t = spawnThread(code, 0, scope);
    ++threads[t].gen;
    Event ev;
    ev.kind = Event::Resume;
    ev.a = t;
    ev.gen = threads[t].gen;
    schedule(0, std::move(ev), 0);
  }

  while (!finished && !queue.empty()) {
    auto it = queue.begin();
    now = it->first;
    TimeSlot& slot = it->second;
    current = &slot;
    statements = 0;
    stepBudget = options.eventBudget;
    for (;;) {
      if (finished) break;
      if (!slot.active.empty()) {
        Event ev = std::move(slot.active.front());
        slot.active.pop_front();
        execute(ev);
        continue;
      }
      if (!slot.inactive.empty()) {
        slot.active.swap(slot.inactive);
        continue;
      }
      if (!slot.nba.empty()) {
        slot.active.swap(slot.nba);
        continue;
      }
      // Postponed region: nothing else is left at this time.
      if (!slot.postponed.empty()) {
        std::deque<Event> postponed;
        postponed.swap(slot.postponed);
        for (Event& ev : postponed) execute(ev);
      }
      checkMonitors();
      if (slot.active.empty() && slot.inactive.empty() && slot.nba.empty() && slot.postponed.empty()) break;
    }
    current = nullptr;
    queue.erase(it);
  }
  flushFiles();
  return exitCode;
}

}  // namespace vams::dig
