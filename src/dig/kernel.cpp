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
  double inPrec = std::round(amount * tenTo(s.timeUnit - s.timePrec));  // in units of the module's precision
  double ticks = inPrec * tenTo(s.timePrec - precision);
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
  schedule(now + ticks, Event::resume(tid, th.gen), ticks == 0 ? sim::Region::Inactive : sim::Region::Active);
}

// ---- events that carry a value ------------------------------------------------------------------------
uint32_t Kernel::WideValues::put(const LogicVec& v) {
  if (free.empty()) {
    values.push_back(v);
    return static_cast<uint32_t>(values.size() - 1);
  }
  const uint32_t id = free.back();
  free.pop_back();
  values[id] = v;
  return id;
}

// obj[elem][lo +: v.width()] gets `v` at `time`.
void Kernel::scheduleWrite(uint64_t time, uint32_t obj, uint32_t elem, int64_t lo, const LogicVec& v,
                           sim::Region region) {
  // (Bits that lie that far outside the variable are dropped there or here.)
  Event& ev = eventsAt(time, region).push();
  ev = {.kind = Event::Nba, .a = obj, .b = elem};
  ev.lo = static_cast<int32_t>(std::clamp<int64_t>(lo, INT32_MIN, INT32_MAX));
  if (v.isInline())
    ev.width = static_cast<uint8_t>(v.width()), ev.x = v.inlineA(), ev.y = v.inlineB();
  else
    ev.x = wideValues.put(v);
}

LogicVec Kernel::writtenValue(const Event& ev) const {
  return ev.width ? LogicVec(ev.width, ev.x, ev.y) : wideValues.values[ev.x];
}

void Kernel::nbaWrite(const Event& ev) {
  if (plan.ofCell(ev.a)) planRun.cellsMoved = true;
  if (ev.width) return writeNarrow(ev.a, ev.b, ev.lo, ev.width, {ev.x, ev.y});
  writeBits(ev.a, ev.b, ev.lo, wideValues.values[ev.x]);
  wideValues.free.push_back(static_cast<uint32_t>(ev.x));
}

// ---- threads ----------------------------------------------------------------------------------------
uint32_t Kernel::spawnThread(uint32_t code, uint32_t pc) {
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
  schedule(now, Event::resume(tid, th.gen));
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

// A registration of thread `tid`, until it goes on; `edge`: Waiter::edge.
Waiter& Kernel::addWaiter(uint32_t tid, uint32_t expr, uint8_t edge) {
  Thread& th = threads[tid];
  uint32_t wid = static_cast<uint32_t>(waiters.size());
  if (freeWaiters.empty())
    waiters.emplace_back();
  else
    wid = freeWaiters.back(), freeWaiters.pop_back();
  Waiter& w = waiters[wid];
  w.thread = tid;
  w.expr = expr;
  w.edge = edge;
  w.live = true;
  w.serial = ++waiterSerial;
  w.isReal = false;
  w.fn = nullptr;
  w.place.width = 0;
  if (!(w.frames.empty() && th.frames.empty())) w.frames = th.frames;
  th.waiters.push_back(wid);
  return w;
}

void Kernel::registerWait(uint32_t tid, uint32_t ecId) {
  Thread& th = threads[tid];
  const EventControl& ec = eventControls[ecId];
  std::vector<std::shared_ptr<Frame>>* saved = curFrames;
  curFrames = &th.frames;
  WaitPlace* const places = netlist.waitPlaces.list.data() + netlist.waitPlaces.start[ecId];
  for (size_t i = 0; i < ec.items.size(); ++i) {
    const uint32_t expr = ec.items[i].expr;
    Waiter& w = addWaiter(tid, expr, ec.items[i].edge);
    const uint32_t wid = th.waiters.back();
    const WaitPlace place = w.edge == 4 || hot.lazy ? WaitPlace{{}, 0} : placeOf(expr, places[i]);
    if (w.edge == 4) {
      // (whatever changes)
    } else if (place.width) {
      w.place = place;
      const Planes v = valueAt(place.bits, place.width);
      w.last = LogicVec(place.width, v.a, v.b);
    } else if (exprs[expr].isReal()) {
      w.isReal = true;
      w.lastReal = evalReal(expr);
    } else {
      Planes v;
      w.last = compiledValue(expr, v) ? LogicVec(exprs[expr].width, v.a, v.b) : evalVec(expr);
      w.lastIndex = eventIndex(expr);
      if (!w.lastIndex.width() && program && expr < program->numExprs) w.fn = program->exprs[expr];
    }
    for (uint32_t o : ec.deps[i]) watch(o, Watch{Watch::Waiter, wid, w.serial});
  }
  curFrames = saved;
}

void Kernel::registerCondWait(uint32_t tid, uint32_t cond) {
  const uint32_t serial = addWaiter(tid, cond, 3).serial, wid = threads[tid].waiters.back();
  std::vector<uint32_t> deps;
  collectReads(cond, deps);
  std::sort(deps.begin(), deps.end());
  deps.erase(std::unique(deps.begin(), deps.end()), deps.end());
  for (uint32_t o : deps) watch(o, Watch{Watch::Waiter, wid, serial});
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
  if ((w.place.width || (w.fn && w.last.width())) && !hot.lazy) {  // at most 64 bits, and no event of an array
    Planes v;
    if (w.place.width) {
      v = valueAt(w.place.bits, w.place.width);
    } else {
      uint64_t planes[2];
      hot.xid = w.expr;
      w.fn(&hot, planes);
      v = {planes[0], planes[1]};
    }
    const Planes was{w.last.inlineA(), w.last.inlineB()};
    w.last.inlineA() = v.a, w.last.inlineB() = v.b;
    if (w.edge ? isEdge(w.edge, bitOf(was), bitOf(v)) : v != was) wake(w.thread);
    return;
  }
  std::vector<std::shared_ptr<Frame>>* saved = curFrames;
  curFrames = &w.frames;
  bool fire = false;
  if (w.edge == 4) {
    fire = true;
  } else if (w.edge == 3) {
    fire = condition(w.expr);
  } else if (w.isReal) {
    double r = evalReal(w.expr);
    fire = r != w.lastReal;
    w.lastReal = r;
  } else {
    LogicVec v = evalNarrow(w.expr);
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
      fire = isEdge(w.edge, w.last.bit(0), v.bit(0));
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
    if (w.kind == Watch::Assign && assigns[w.id].isPort) {  // it hands the strengths on: a turn beside the one it has
      netlist.stale.set(netlist.ofAssign[w.id]);
      schedule(now, {.kind = Event::Evaluate, .a = netlist.ofAssign[w.id], .b = 1});
    }
    if (w.kind == Watch::Gate) wakeElements(netlist.ofGate[w.id], 1, true);
  }
}

// The value of `obj` changed: whoever waits for it is told. First what the static schedule knows (dig/plan.h): the
// readers in the sweep are marked (`sweepToo`), the clocked processes and the others with an edge list are woken where
// their thread would have been: before every waiter registered after them. Then the netlist, then the waiters.
void Kernel::notify(uint32_t obj, const Change& change, bool sweepToo) {
  obj = rep(obj);
  if (obj >= netlist.fans.size() || cycle.touching) return;  // (none yet: a constant function while the plan is made)
  cycle.fresh = 0;
  if (cycle.active && cycle.captured[obj]) [[unlikely]]
    capturedWrite(obj, change.elem);
  const FanOut& fan = netlist.fans[obj];
  if (sweepToo && fan.marks) markReaders(obj, change);
  const uint8_t edges = fan.sensed && !cycle.still ? edgesNow(obj) : 0;
  if (fan.count) wakeReaders(obj, change);
  if (edges || fan.waited) tellWaiters(obj, edges);
}

// Which of Plan::Sense::edge a change of `obj` is, a bit each. (It is one: bit 0 is set.)
uint8_t Kernel::edgesNow(uint32_t obj) {
  if (objects[obj].kind == ObjKind::Real) return 1;
  const Bit from = static_cast<Bit>(planRun.last[obj]), to = objVal(obj, 0).bit(0);
  planRun.last[obj] = static_cast<uint8_t>(to);
  return static_cast<uint8_t>(1 | isEdge(1, from, to) << 1 | isEdge(2, from, to) << 2);
}

// ... the processes of the schedule that wait for one of `edges` (0: none does), and the waiters.
void Kernel::tellWaiters(uint32_t obj, uint8_t edges) {
  const FanOut& fan = netlist.fans[obj];
  const Plan::Sense *const sense = plan.senses.begin(obj), *const senseEnd = edges ? plan.senses.end(obj) : sense;
  auto fireBefore = [&](uint32_t serial) {  // the targets that began to wait before `serial`
    for (const Plan::Sense* s = sense; s != senseEnd; ++s)
      if ((edges >> s->edge & 1) && planRun.serial[s->target] < serial) fire(s->target);
  };
  uint32_t fired = 0;
  auto waits = [&](const Watch& w) {
    return waiters[w.id].live && waiters[w.id].serial == w.serial;
  };
  // Those whose wait has ended leave the list on the way. (Not under another notify: it may be in the middle of it.)
  const bool tidy = ++notifyDepth_ == 1;
  const size_t n = watchers[obj].size();
  size_t kept = fan.dynamic;
  for (size_t i = kept; i < n; ++i) {
    const Watch w = watchers[obj][i];
    bool stays = true;
    switch (w.kind) {
      case Watch::Waiter:
        if ((stays = waits(w))) {
          if (sense != senseEnd && w.serial > fired) fireBefore(fired = w.serial);
          checkWaiter(w.id);
          stays = waits(w);
        }
        break;
      case Watch::Monitor: monitorTouched(w.id, w.serial); break;
      case Watch::Override:
        stays = overrides[w.id].serial == w.serial;
        if (stays && !std::exchange(overrides[w.id].pending, true)) scheduleOverride(w.id, w.serial);
        break;
      case Watch::PathSource:
        if (!settled_) pathSourceChanged(w.id);
        break;
      case Watch::Pla:
        if (!std::exchange(plas[w.id].pending, true)) schedule(now, {.kind = Event::PlaEval, .a = w.id});
        break;
      case Watch::Assign:
      case Watch::Gate:
      case Watch::Timing:
      case Watch::Switch: break;  // (of the netlist)
    }
    if (stays && tidy) watchers[obj][kept++] = w;
  }
  if (sense != senseEnd) fireBefore(UINT32_MAX);
  --notifyDepth_;
  if (!tidy || kept == n) return;
  std::vector<Watch>& list = watchers[obj];
  list.erase(list.begin() + static_cast<std::ptrdiff_t>(kept), list.begin() + static_cast<std::ptrdiff_t>(n));
  noteWatches(obj);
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
void Kernel::scheduleNba(std::span<const Thread::NbaPart> parts, const LogicVec& value, double real, uint64_t time) {
  // The rightmost target takes the least significant bits.
  int64_t pos = 0;
  for (size_t i = parts.size(); i-- > 0;) {
    const Thread::NbaPart& p = parts[i];
    if (p.valid && p.isReal)
      schedule(time, Event::writeReal(p.obj, p.elem, real), sim::Region::Nba);
    else if (p.valid)
      scheduleWrite(time, p.obj, p.elem, p.lo,
                    parts.size() == 1 && value.width() == p.width ? value : lv::select(value, pos, p.width),
                    sim::Region::Nba);
    pos += p.width;
  }
}

// lval <= [timing] expr, evaluated now (9.2.2); the thread goes on.
void Kernel::assignLater(const Thread& th, const Instr& in) {
  Value v = value(in.b);
  std::vector<ResolvedLval> several;
  ResolvedLval one{};
  std::span<const ResolvedLval> parts(&one, 1);
  if (lvals[in.a].op == LOp::Concat)
    resolveLval(in.a, several), parts = several;
  else
    one = resolveLeaf(in.a);
  const double real = v.isReal                                               ? v.r
                      : std::ranges::any_of(parts, &Thread::NbaPart::isReal) ? lv::toReal(v.v, exprs[in.b].isSigned())
                                                                             : 0.0;
  LogicVec bits = v.isReal ? lv::fromReal(v.r, lvals[in.a].width) : std::move(v.v);
  if (in.c == kNone32) return scheduleNba(parts, bits, real, now);
  const uint32_t kind = extra[in.c + 1], timing = extra[in.c + 2], count = extra[in.c + 3];
  if (kind == 1) return scheduleNba(parts, bits, real, now + delayOf(timing, in.scope));
  // An event control: a detached thread waits for it, then schedules the update.
  int64_t repeat = 1;
  if (kind == 3 && !evalInt(count, repeat)) repeat = 0;
  if (repeat <= 0) return scheduleNba(parts, bits, real, now);
  statements += 64;  // (a runaway makes one of these each time, and they stay)
  const uint32_t helper = spawnThread(th.code, th.pc);
  Thread& h = threads[helper];
  h.detached = true;
  h.frames = th.frames;
  h.nbaParts.assign(parts.begin(), parts.end());
  h.nbaValue = std::move(bits);
  h.nbaReal = real;
  h.nbaEvent = timing;
  h.nbaRepeat = repeat;
  registerWait(helper, timing);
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
      assign(in.a, value(in.b));
      ++th.pc;
      return !finished;
    }
    case SOp::AssignNB:
      ++th.pc;
      assignLater(th, in);
      return true;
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
    case SOp::JumpIfNot: th.pc = condition(in.b) ? th.pc + 1 : in.a; return !finished;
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
        LogicVec sel = evalNarrow(in.a);
        for (uint32_t i = 0; i < n; i += 2) {
          LogicVec item = evalNarrow(extra[in.b + 1 + i]);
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
      if (condition(in.b)) {
        ++th.pc;
        return true;
      }
      if (tid == kNone32) return noTiming("a wait statement");
      th.state = ThreadState::Waiting;
      registerCondWait(tid, in.b);  // the pc stays: the condition is looked at again on wake-up
      return false;
    case SOp::Trigger: {
      ++th.pc;
      if (lvals[in.a].op == LOp::Concat) return true;
      const ResolvedLval r = resolveLeaf(in.a);
      if (!r.valid || objects[r.obj].kind != ObjKind::Event) return true;
      uint64_t& count = objVal(r.obj, r.elem).inlineA();  // of the times it has been triggered, in 32 bits
      count = (count + 1) & 0xffffffff;
      changedIn(r.obj);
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
                    args[i].isReal ? lv::fromReal(args[i].r, p.width) : lv::resize(args[i].v, p.width, false));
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
        uint32_t child = spawnThread(th.code, extra[in.a + 1 + i]);
        Thread& c = threads[child];
        c.parent = tid;
        c.frames = threads[tid].frames;
        c.scopes = inherited;
        ++c.gen;
        schedule(now, Event::resume(child, c.gen));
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
bool Kernel::compiledValue(uint32_t expr, Planes& v) {
  if (!program || expr >= program->numExprs || !program->exprs[expr]) return false;
  uint64_t w[2];
  hot.xid = expr;
  program->exprs[expr](&hot, w);
  v = {w[0], w[1]};
  return true;
}
bool Kernel::fastValue(uint32_t expr, Planes& v) {
  if (compiledValue(expr, v)) return true;
  const uint32_t ops = hot.lazy ? kNone32 : flat.of(*this, expr);
  if (ops == kNone32) return false;
  v = evalFlat(ops);
  return true;
}
LogicVec Kernel::evalNarrow(uint32_t expr) {
  Planes v;
  return fastValue(expr, v) ? LogicVec(exprs[expr].width, v.a, v.b) : evalVec(expr);
}
Planes Kernel::lowPlanes(uint32_t expr) {
  Planes v;
  if (fastValue(expr, v)) return v;
  const LogicVec whole = evalVec(expr);
  return {whole.a()[0], whole.b()[0]};
}
Value Kernel::value(uint32_t expr) {
  return exprs[expr].isReal() ? eval(expr) : Value{evalNarrow(expr)};
}
bool Kernel::condition(uint32_t expr) {  // x and z are not true (9.4)
  return exprs[expr].isReal() ? evalReal(expr) != 0.0 : lv::truth(evalNarrow(expr)) == Bit::One;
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
    schedule(now + ticks, Event::resume(tid, th.gen));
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
  schedule(now + t, {.kind = Event::NetUpdate, .a = obj, .b = elem, .x = p.gen});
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
  schedule(now + t, {.kind = Event::NetDecay, .a = obj, .b = elem, .x = st.gen});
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
    netMoves(obj, elem);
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
  netMoves(obj, elem);
  cur = std::move(nv);
  changed(obj);
}

// Driver `d` has a new value or strength: its bits of the net are resolved again.
void Kernel::resolveNet(uint32_t d) {
  const Driver& dr = drivers[d];
  const uint32_t obj = rep(dr.obj);
  if (dr.width > 64 || dr.lo < 0 || dr.lo + dr.width > objects[obj].width || !bitByBit(obj, dr.elem))
    return resolveNet(obj, dr.elem);
  resolveBits(obj, dr.elem, static_cast<uint32_t>(dr.lo), dr.width);
}

// Whether each bit of a net goes by its own drivers alone, and all bits have been resolved with their strengths.
bool Kernel::bitByBit(uint32_t obj, uint32_t elem) const {
  const Object& o = objects[obj];
  return o.kind == ObjKind::Net && o.net != NetType::Trireg && !elaborating && objOverrides.empty() &&
         !(obj < objSwitches.size() && !objSwitches[obj].empty()) && !netDelays.contains(obj) &&
         netStrength.contains((uint64_t(obj) << 32) | elem);
}

const Rows<Kernel::BitDriver>& Kernel::bitDrivers(uint32_t obj) {
  if (bitDriversOf_.size() < objects.size()) bitDriversOf_.resize(objects.size(), 0);
  if (const uint32_t made = bitDriversOf_[obj]) return bitDrivers_[made - 1];
  const Object& o = objects[obj];
  Rows<BitDriver> rows;
  rows.start.assign(size_t(o.count) * o.width + 1, 0);
  auto each = [&](auto&& fn) {  // fn(row, driver, its bit)
    for (uint32_t d : objDrivers[obj]) {
      const Driver& dr = drivers[d];
      for (uint32_t i = 0; i < dr.width && dr.elem < o.count; ++i)
        if (const int64_t at = int64_t(dr.lo) + i; at >= 0 && at < int64_t(o.width))
          fn(size_t(dr.elem) * o.width + static_cast<size_t>(at), d, i);
    }
  };
  each([&](size_t row, uint32_t, uint32_t) { ++rows.start[row + 1]; });
  for (size_t i = 1; i < rows.start.size(); ++i) rows.start[i] += rows.start[i - 1];
  rows.list.resize(rows.start.back());
  std::vector<uint32_t> at(rows.start.begin(), rows.start.end() - 1);
  each([&](size_t row, uint32_t d, uint32_t bit) { rows.list[at[row]++] = {d, bit}; });
  bitDrivers_.push_back(std::move(rows));
  bitDriversOf_[obj] = static_cast<uint32_t>(bitDrivers_.size());
  return bitDrivers_.back();
}

// What resolveNet does, for at most 64 bits of a net with strengths (bitByBit).
void Kernel::resolveBits(uint32_t obj, uint32_t elem, uint32_t lo, uint32_t width) {
  const Object& o = objects[obj];
  const Rows<BitDriver>& of = bitDrivers(obj);
  const sim::NetKind kind = netKind(o.net);
  std::vector<uint8_t>& strength = netStrength.find((uint64_t(obj) << 32) | elem)->second;
  LogicVec& cur = objVal(obj, elem);
  uint64_t diff = 0;
  bool strengthOnly = false;
  std::array<sim::SRange, 64> some;
  std::vector<sim::SRange> many;  // (more drivers than that on one bit)
  for (uint32_t i = 0; i < width; ++i) {
    const uint32_t row = elem * o.width + lo + i, n = of.start[row + 1] - of.start[row];
    if (n > some.size()) many.resize(n);
    sim::SRange* const ranges = n > some.size() ? many.data() : some.data();
    for (uint32_t k = 0; k < n; ++k) {
      const auto [d, bit] = of.list[of.start[row] + k];
      const Driver& dr = drivers[d];
      ranges[k] =
          dr.strength.empty() ? sim::rangeOf(dr.value.bit(bit), dr.str0, dr.str1) : sim::unpackRange(dr.strength[bit]);
    }
    const sim::SRange r = sim::resolveBit({ranges, n}, kind, Bit::X, 0);
    const uint8_t packed = sim::packRange(r);
    strengthOnly = strengthOnly || strength[lo + i] != packed;
    strength[lo + i] = packed;
    const Bit value = sim::valueOf(r);
    if (value == cur.bit(lo + i)) continue;
    if (!diff) netMoves(obj, elem);
    cur.setBit(lo + i, value);
    diff |= uint64_t(1) << i;
  }
  if (diff)
    changed(obj, {elem, lo, diff, true});
  else if (strengthOnly)
    strengthChanged(obj);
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

void Kernel::evalAssign(uint32_t id) {
  if (!accessAssignWatch.empty()) [[unlikely]]
    if (auto it = accessAssignWatch.find(id); it != accessAssignWatch.end()) bumpDriverUpdates(it->second);  // 9.22.5
  ContAssign& a = assigns[id];
  curScope = a.scope;
  curFrames = nullptr;
  Planes planes;  // by the program's function for it, if it has one
  LogicVec v = compiledValue(a.expr, planes) ? LogicVec(exprs[a.expr].width, planes.a, planes.b) : evalVec(a.expr);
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
  schedule(now + d, {.kind = Event::DriveAssign, .a = id, .x = a.generation});
}

void Kernel::driveAssign(uint32_t id, const LogicVec& v) {
  ContAssign& a = assigns[id];
  if (plan.delays.on && plan.swept[id]) {
    movedAt_ = now;
    return lvals[a.lval].width > 64 ? driveWide(a, v, kNone32, 0, true) : driveUnit(a, {v.a()[0], v.b()[0]});
  }
  int64_t pos = lvals[a.lval].width;
  std::vector<uint32_t> touched;  // the drivers first: resolving a net can re-enter through notifications
  for (uint32_t d : a.drivers) {
    Driver& dr = drivers[d];
    pos -= dr.width;
    if (dr.obj == kNone32) continue;
    const bool whole = v.width() == dr.width;
    if (netlist.outputOf(d).mode != Output::General) {  // (alone on its net among these: NetlistMaker::markTwice)
      drive(d, whole ? v : lv::select(v, pos, dr.width));
      continue;
    }
    LogicVec slice = whole ? v : lv::select(v, pos, dr.width);
    const bool strengths = a.isPort && passStrength(a.expr, v, pos, dr);
    if (slice == dr.value && !strengths) continue;
    dr.value = std::move(slice);
    touched.push_back(d);
  }
  resolveNets(touched);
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
    Bit was = g.lastInputs[i], is = inputOf(g, i);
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
      for (size_t i = 0; i < g.inputs.size(); ++i) cur[i] = inputOf(g, i);
      g.udpState = t.evalComb(cur);
      g.lastInputs = std::move(cur);
    }
    return g.udpState;
  }
  auto in = [&](size_t i) {
    Bit b = inputOf(g, i);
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
      Bit data = inputOf(g, 0), ctl = in(1);
      bool activeHigh = g.kind == GateKind::Nmos || g.kind == GateKind::Rnmos;
      if (ctl == Bit::X) return data == Bit::Z ? Bit::Z : Bit::X;
      return ((ctl == Bit::One) == activeHigh) ? data : Bit::Z;
    }
    case GateKind::Cmos:
    case GateKind::Rcmos: {
      Bit data = inputOf(g, 0), n = in(1), p = in(2);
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
    Bit data = inputOf(g, 0), ctl = inputOf(g, 1);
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
  schedule(now + d, {.kind = Event::DriveGate, .a = id, .x = g.generation});
}

void Kernel::driveGate(uint32_t id, Bit v) {
  const Gate& g = gates[id];
  std::vector<uint32_t> touched;
  for (uint32_t d : g.outDrivers) {
    Driver& dr = drivers[d];
    if (dr.obj == kNone32) continue;
    LogicVec nv = LogicVec::fromBit(v);
    if (netlist.outputOf(d).mode != Output::General) {
      drive(d, nv);
      continue;
    }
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
    touched.push_back(d);
  }
  resolveNets(touched);
}

// Several drivers of one assignment or gate have changed. Two on the same net are one change of it.
void Kernel::resolveNets(const std::vector<uint32_t>& changedDrivers) {
  for (uint32_t d : changedDrivers) {
    const uint32_t obj = rep(drivers[d].obj);
    const auto same = [&](uint32_t other) {
      return other != d && rep(drivers[other].obj) == obj;
    };
    if (std::ranges::any_of(changedDrivers, same))
      resolveNet(obj, drivers[d].elem);
    else
      resolveNet(d);
  }
}

// The rule for primitives without a delay (flip-flops of a cell library): one gives its output at once, and all the logic behind it has
// settled before the first `<=` of the time step is made. The plan has it as a process that writes with `<=` itself (Plan::cells), in the
// same round as all the others. So who reads AT A MOMENT in that step, woken by another `<=`, has to find that logic settled. These do:
//
//   * a group of clocked processes, or one of them at time 0         RunGroup, RunMember
//   * a process with an event list that the plan runs                RunExact
//   * a thread                                                       Resume
//   * a block that keeps its value until what it names changes, and  Evaluate, EvaluateSome: after all the others here
//     reads more than that (Plan::Keep::Listed), by an event
//   * the sweep, which may hold such blocks                          Sweep
//
// All else is a function, and is evaluated again when what it reads changes, or looks when the time step is over ($strobe, $monitor, a
// dump). Where no order among these helps, a latch that closes in the same step, the primitive stays one (udp_plan.cpp, someoneTells).
// A clocked process that writes with `=` needs none of this: it runs in the active region under the plan, too, and its variables have
// their values before any `<=`.
// (For whoever finds another reader: the other way is a region of their own for these registers, ahead of that of the `<=`. In a program
// the kernels' cycle would have to be two.)
bool Kernel::readsNow(const Event& ev) const {
  switch (ev.kind) {
    case Event::RunGroup:
    case Event::RunMember:
    case Event::RunExact:
    case Event::Resume: return true;
    case Event::Sweep: return !plan.naming.empty();
    case Event::Evaluate:
    case Event::EvaluateSome: return holdsKept(ev);
    default: return false;
  }
}
bool Kernel::isKept(uint32_t element) const {
  return element >= netlist.units && element - netlist.units < plan.queuedUnits &&
         plan.keep(element - netlist.units) == Plan::Keep::Listed;
}
// fn(element) for those that an evaluation is for, until it is true.
template <class Fn>
static bool anyElement(const Event& ev, Fn&& fn) {
  if (ev.kind == Event::Evaluate) {
    for (uint32_t i = 0; i < ev.b; ++i)
      if (fn(ev.a + i)) return true;
    return false;
  }
  for (uint64_t left = ev.x; left; left &= left - 1)
    if (fn(ev.a + static_cast<uint32_t>(std::countr_zero(left)))) return true;
  return false;
}
bool Kernel::holdsKept(const Event& ev) const {
  return anyElement(ev, [&](uint32_t e) { return isKept(e); });
}
// `own`: the event whose turn it is, if it is an evaluation: it is carried out here.
void Kernel::settleCells(const Event* own) {
  planRun.cellsMoved = false;
  EventQueue<Event>::List& due = sched.list(now);
  std::vector<Event> first;
  std::vector<uint32_t> kept;
  if (own) first.push_back(*own);
  for (;;) {
    uint32_t left = due.head;
    for (uint32_t i = due.head; i < due.size; ++i)
      due.items[i].evaluates() ? first.push_back(due.items[i]) : void(due.items[left++] = due.items[i]);
    due.size = left;
    if (due.done()) due.clear();
    if (first.empty() || finished) break;
    for (const Event& ev : std::exchange(first, {}))
      if (!holdsKept(ev)) {
        if (!finished) execute(ev);
      } else {
        anyElement(ev, [&](uint32_t e) {
          isKept(e) ? kept.push_back(e) : execute({.kind = Event::Evaluate, .a = e, .b = 1});
          return finished;
        });
      }
  }
  for (uint32_t e : kept)
    if (!finished) execute({.kind = Event::Evaluate, .a = e, .b = 1});
  if (planRun.sweepQueued && !finished) sweepEvent();
}

// ---- the main loop ------------------------------------------------------------------------------------
void Kernel::execute(const Event& ev) {
  const bool reader = ev.kind == Event::Resume || ev.kind == Event::RunExact || ev.kind == Event::Strobe;
  if (planRun.cellsMoved && readsNow(ev)) [[unlikely]] {
    settleCells(ev.evaluates() ? &ev : nullptr);
    if (ev.evaluates()) return;
  }
  // A thread finds the combinational logic settled: of the orders 11.4.2 allows, the one in
  // which nobody sees logic halfway (what somebody waits for goes step by step: Plan::queuedUnits).
  // So does a group whose clock comes from that logic (step_order.h).
  // (Not one that begins: `reg a = 0, b = 1; wire c = f(a);` with a function that reads `b` has both.)
  // Nor before the clocked processes of cells have begun to wait: `reg rn = 0;` resets them at time 0 over their ports.
  if (reader && planRun.sweepQueued && !(plan.delays.on && planRun.unarmed) &&
      !(plan.shorts && now == 0 && ev.kind == Event::Resume && threads[ev.a].pc == 0))
    sweepEvent();
  const bool unit = ev.evaluates() && ev.a >= netlist.units;
  if (cycle.stale && !cycle.hide && ev.kind != Event::Cycle && ev.kind != Event::Sweep && !unit &&
      (ev.kind != Event::RunGroup || cycle.apart[ev.a]))
    settleForReaders();  // somebody may look (cycle.cpp)
  switch (ev.kind) {
    case Event::Resume: {
      Thread& th = threads[ev.a];
      if (th.gen != ev.x || th.state == ThreadState::Done) return;  // disabled or re-woken since
      runThread(ev.a);
      return;
    }
    case Event::Evaluate:
    case Event::EvaluateSome: evaluate(ev); return;
    case Event::Drive: arrive(ev); return;
    case Event::DriveAssign:
      if (assigns[ev.a].generation == ev.x) driveAssign(ev.a, assigns[ev.a].last);
      return;
    case Event::DrivePath: drivePath(ev); return;
    case Event::DriveGate:
      if (gates[ev.a].generation == ev.x) driveGate(ev.a, gates[ev.a].state);
      return;
    case Event::Nba: nbaWrite(ev); return;
    case Event::NbaReal: writeReal(ev.a, ev.b, ev.real()); return;
    case Event::Strobe: strobe(ev); return;
    case Event::TimingTimer:
      if (ev.b == 0 && ev.x == timingChecks[ev.a].timerGen)  // an event at the limit itself is in time (15.3.2): the
                                                             // updates of this moment come first
        schedule(now, {.kind = Event::TimingTimer, .a = ev.a, .b = 1, .x = ev.x}, sim::Region::Nba);
      else
        timingTimer(ev.a, ev.x);
      return;
    case Event::NetUpdate: {
      NetPending& p = netPending[(uint64_t(ev.a) << 32) | ev.b];
      if (p.gen != ev.x || !p.active) return;
      p.active = false;
      LogicVec& cur = objVal(ev.a, ev.b);
      if (cur == p.target) return;
      netMoves(ev.a, ev.b);
      cur = p.target;
      changed(ev.a);
      return;
    }
    case Event::TimingDelayed:
      timingTransition(ev.a, ev.b != 0, static_cast<Bit>(ev.lo / 4), static_cast<Bit>(ev.lo % 4), ev.x != 0);
      return;
    case Event::NetDecay: {
      auto it = decays.find((uint64_t(ev.a) << 32) | ev.b);
      if (it == decays.end() || it->second.gen != ev.x || !it->second.storing) return;
      std::vector<sim::SRange> own = ownRanges(ev.a, ev.b);
      LogicVec nv = objVal(ev.a, ev.b);
      for (uint32_t i = 0; i < nv.width() && i < own.size(); ++i)
        if (own[i].lo == 0 && own[i].hi == 0) nv.setBit(i, Bit::X);
      LogicVec& cur = objVal(ev.a, ev.b);
      if (cur == nv) return;
      netMoves(ev.a, ev.b);
      cur = std::move(nv);
      changed(ev.a);
      return;
    }
    case Event::OverrideEval: applyOverride(ev.a, ev.b); return;
    case Event::PlaEval: plaEvaluate(plas[ev.a]); return;
    case Event::SwitchState:
      if (switches[ev.a].generation == ev.x) applySwitchState(ev.a, static_cast<uint8_t>(ev.b));
      return;
    case Event::VpiPut:
    case Event::VpiMarker:
      if (vpiOn) vpiExecute(ev);
      return;
    case Event::Sweep:
    case Event::RunGroup:
    case Event::Cycle:
    case Event::RunMember:
    case Event::RunExact:
    case Event::Arm:
    case Event::RunFirst: planEvent(ev); return;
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
    s.statements = s.netlist.evaluated = 0, s.planRun.cellsMoved = false;
    s.stepBudget = s.eventBudget;
    if (s.vpiOn) s.vpiBeginSlot();  // the VPI of a mixed-signal run (as run()'s)
    if (s.finished) s.sched.stop();
  }
  void execute(const Event& ev) {
    if (ev.evaluates() && !s.cycle.stale && !s.planRun.cellsMoved)
      s.evaluate(ev);
    else if (ev.kind == Event::Drive && !s.cycle.stale)
      s.arrive(ev);
    else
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

// VERA_DIG_SHAKE=n, for tests: the components of a compiled program leave their kernels after events that the number n draws, and enter again
// soon; and no list of events has room. What the program prints must stay the same (Kernel::leaveCycles says what that takes, and where it is
// not so yet).
struct ShakenClient : SlotClient {
  uint64_t state;
  uint32_t draw(uint32_t n) {  // 0 .. n - 1
    state ^= state << 13, state ^= state >> 7, state ^= state << 17;
    return static_cast<uint32_t>(state >> 32) % n;
  }
  void shake() {
    for (uint32_t i = 0; i < s.cycle.comps.size() && !s.finished; ++i)
      if (Kernel::CycleRun::Component& x = s.cycle.comps[i]; !x.in)
        x.wait = draw(2), x.backoff = 1;
      else if (!draw(6))
        s.leaveCycles(i);
  }
  void execute(const Event& ev) {
    if (ev.kind == Event::Cycle && ev.b == s.cycle.waits) {  // ... and in the turn of their cycle (Kernel::cycleWaits)
      s.cycle.hasTurn = true;
      shake();
      s.cycle.hasTurn = false;
    }
    SlotClient::execute(ev);
    shake();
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
  if (goesOn != kNone32 && !finished) {  // a run that was saved: in the middle of a thread, and of a time step
    client.beginSlot(now);
    settleWait_ = 1;  // (enterSettled: it is not the beginning of a step)
    sched.before([&] { runThread(std::exchange(goesOn, kNone32)); });
  }
  free_ = !vpiOn;
  if (const char* n = std::getenv("VERA_DIG_SHAKE"); n && !finished) {
    ShakenClient shaken{{*this}, std::strtoull(n, nullptr, 10) * 0x9E3779B97F4A7C15u | 1};
    EventQueue<Event>::tight = true;
    sched.run(shaken);
  } else if (!finished) {
    sched.run(client);
  }
  free_ = false;
  // $finish ends the time step: what $monitor and the dump would have seen at its end
  // is still shown (17.1.3, 18.1).
  if (cycle.stale && !cycle.hide) settleForReaders();
  if (program && std::getenv("VERA_DIG_STATS"))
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
  if (restart) return loadState();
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
  startPlan();
  makeNetlist();

  if (vpiOn) vpiStartOfSimulation();
  // Time 0: every continuous assignment and primitive is evaluated, every process starts,
  // in source order.
  for (uint32_t i = 0; i < assigns.size(); ++i) {
    if (assigns[i].collapsed || (plan.on && plan.swept[i]))
      continue;  // an input port collapsed onto its actual (Sim::collapseInputPorts), or a unit of the sweep
    wakeElements(netlist.ofAssign[i], 1, true);
  }
  for (uint32_t u = 0; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && (!plan.units[u].proc || plan.units[u].id >= plan.made)) mark(u);
  startMade();
  for (uint32_t i = 0; i < gates.size(); ++i) wakeElements(netlist.ofGate[i], 1, true);
  for (uint32_t i = 0; i < switches.size(); ++i)
    if (switches[i].ctl != kNone32) switchControl(i);
  // The continuous assignments and primitives settle at time 0 before the processes start
  // (the order of the two is the simulator's, 11.4.1).
  struct Settle {
    Kernel& s;
    void beginSlot(uint64_t t) {
      s.now = t;
      s.statements = s.netlist.evaluated = 0, s.planRun.cellsMoved = false;
      s.stepBudget = s.eventBudget;
    }
    void execute(const Event& ev) { s.execute(ev); }
    void endOfSlot() {}
  } settle{*this};
  if (settleFirst) sched.run(settle, 0);
  // An `always @*` runs once, also if nothing that it reads changes any more: after the `initial` blocks, before the `always` blocks that start behind them
  // (Sim::orderProcesses).
  std::vector<Event> first;
  auto runFirst = [&] {
    for (const Event& ev : first) schedule(0, ev);
    first.clear();
  };
  for (uint32_t i = 0; i < processes.size() && i < plan.made; ++i) {
    const bool planned = plan.on && plan.mode[i] != Plan::Mode::Thread;
    if (processIsAlways[i] && i && !processIsAlways[i - 1]) runFirst();
    uint32_t t = kNone32;
    if (planned) {
      schedule(0, {.kind = Event::Arm, .a = i});
    } else {
      t = spawnThread(processes[i].first, 0);
      ++threads[t].gen;
      schedule(0, Event::resume(t, threads[t].gen));
    }
    if (processIsAlways[i] == kRunsAtStart) first.push_back({.kind = Event::RunFirst, .a = i, .b = t});
  }
  runFirst();
}

}  // namespace vams::dig
