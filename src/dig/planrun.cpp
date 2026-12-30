// Running the static schedule (dig/plan.h): marks, the sweep, groups and exact processes, by
// walking the tables. A compiled program's kernels take over most of it (cycle.cpp), to the
// same effect, once every process has started (time 0 starts them one at a time, in source order).
#include <algorithm>
#include <bit>
#include <cstring>

#include "vams/dig/kernel.h"

namespace vams::dig {

// The nets have their first values, nothing has run yet.
void Kernel::startPlan() {
  planRun = PlanRun();
  if (!plan.on) return;
  PlanRun& r = planRun;
  const size_t targets = plan.groups.size() + plan.exact.size();
  r.dirty.assign(plan.units.size() / 64 + 2, 0);
  r.armed.assign(r.dirty.size(), 0);
  r.memberArmed.assign(plan.members.size(), 0);
  r.queued.assign(targets, 0);
  r.armedMembers.assign(plan.groups.size(), 0);
  r.serial.assign(targets, 0);
  for (uint32_t u = 0; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && (!plan.units[u].proc || plan.units[u].id >= plan.made))
      r.armed[u >> 6] |= uint64_t(1) << (u & 63);
  r.ran.assign(plan.units.size(), 1);
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && plan.units[u].proc && plan.units[u].id < plan.made) r.ran[u] = 0, ++r.unran;
  for (uint32_t i = 0; i < plan.mode.size() && i < plan.made; ++i) r.unarmed += plan.mode[i] != Plan::Mode::Thread;
  r.last.assign(objects.size(), 0);
  for (uint32_t o = 0; o < objects.size(); ++o)
    if (plan.senses.begin(o) != plan.senses.end(o) && objects[o].kind != ObjKind::Real)
      r.last[o] = static_cast<uint8_t>(objVal(o, 0).bit(0));
  if (planThread_.empty()) planThread_.emplace_back();
  r.thread = &planThread_.front();
  startCycles();
  // What the plan watches is not watched one by one.
  for (std::vector<Watch>& ws : watchers)
    std::erase_if(ws, [&](const Watch& w) { return w.kind == Watch::Assign && plan.swept[w.id]; });
}

// The clocked processes that the plan has made of primitives run once at time 0 (they look at what has changed since
// before it), then wait.
void Kernel::startMade() {
  PlanRun& r = planRun;
  for (uint32_t i = plan.made; plan.on && i < plan.mode.size(); ++i) {
    const uint32_t place = plan.placeOf[i];
    if (plan.mode[i] == Plan::Mode::Group) {
      uint32_t g = 0;
      while (place >= plan.groups[g].batches.back().first + plan.groups[g].batches.back().count) ++g;
      schedule(0, {.kind = Event::RunMember, .a = place, .b = g});
      ++r.starting;
    } else if (plan.mode[i] == Plan::Mode::Exact) {
      schedule(0, {.kind = Event::RunExact, .a = place});
      r.queued[plan.groups.size() + place] = 1;
    }
  }
}

void Kernel::planMissed(uint32_t obj) {
  std::fprintf(stderr, "vamsc: internal error: digital plan: `%s` is watched but not in Plan::observed\n",
               std::string(symText(objects[obj].name)).c_str());
  std::abort();
}

void Kernel::requestSweep() {
  if (planRun.sweepQueued || planRun.inSweep) return;
  planRun.sweepQueued = true;
  if (segment_ && cycle.hide && sched.idleNow()) {
    direct_.push_back(kNone32);
    return;
  }
  queueSweep();
}

void Kernel::queueSweep() {
  schedule(now, {.kind = Event::Sweep});
}

void Kernel::mark(uint32_t unit) {
  if (!isArmed(unit)) return;
  if (unit < plan.queuedUnits) {
    if (!netlist.woken.test(netlist.units + unit)) wakeElements(netlist.units + unit, 1, true);
    return;
  }
  if (cycle.hide) {
    if (!planRun.unran || !cycle.wakes[unit]) return requestSweep();  // evaluated when somebody looks (Kernel::touch)
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      if (cycle.comps[i].in) leaveCycles(i);  // an `always` block that has never run is about to: in the sweep
  }
  planRun.dirty[unit >> 6] |= uint64_t(1) << (unit & 63);
  planRun.sweepDirty = true;
  requestSweep();
}

// Marks what reads a change. An element (dig/netlist.h) gives everything that reads its net a turn, whatever bits have
// changed: a unit with events of its own gets its event, and the sweep comes, though none of its units need be dirty.
void Kernel::markReaders(uint32_t obj, const Change& c) {
  if (netlist.fans[obj].units) return;  // (they are among the calls: Kernel::wakeReaders)
  const uint64_t mask = c.mask && objects[obj].width <= 64 ? c.mask << c.lo : ~uint64_t(0);
  if (!plan.queuedUnits && !(cycle.hide && planRun.unran)) return markSwept(obj, c, mask);
  const uint32_t turns = c.element ? plan.queuedUnits : 0;
  uint32_t first = 0, count = 0;  // units that follow each other, to be woken together
  auto wakeThem = [&] {
    if (count) wakeElements(netlist.units + first, std::exchange(count, 0), true);
  };
  auto tell = [&](const Plan::Fan& f, bool changed) {
    const bool reads = changed && f.mask & mask;
    if (!isArmed(f.unit) || !(reads || turns)) return;
    if (f.unit >= plan.queuedUnits) {
      wakeThem();
      return reads ? mark(f.unit) : requestSweep();
    }
    if (f.unit != first + count) wakeThem();
    if (!count) first = f.unit;
    ++count;
  };
  for (const Plan::Fan *f = plan.objFan.begin(obj), *e = plan.objFan.end(obj); f != e; ++f) tell(*f, true);
  wakeThem();
  if (cycle.active && obj < plan.unnamed.size() && plan.unnamed[obj]) requestSweep();
  if (obj < plan.cellBase.size() && plan.cellBase[obj] != kNone32) {
    const uint32_t base = plan.cellBase[obj], one = base + c.elem;
    const bool all = c.elem == kNone32 || turns;
    for (uint32_t i = all ? base : one, last = all ? base + objects[obj].count - 1 : one; i <= last; ++i)
      for (const Plan::Fan *f = plan.cellFan.begin(i), *e = plan.cellFan.end(i); f != e; ++f)
        tell(*f, c.elem == kNone32 || i == one);
    wakeThem();
  }
  if (c.element && !turns && sweepReads(obj)) requestSweep();
}

// ... when all of them are the sweep's. While the kernels have the logic (CycleRun::hide) none is marked: it is evaluated
// when somebody looks (Kernel::touch).
void Kernel::markSwept(uint32_t obj, const Change& c, uint64_t mask) {
  PlanRun& r = planRun;
  const uint64_t marks = cycle.hide ? 0 : ~uint64_t(0);
  auto markAll = [&](const Plan::Fan* f, const Plan::Fan* end) {
    uint64_t read = 0;
    for (; f != end; ++f) {
      const uint64_t unit = uint64_t((f->mask & mask) != 0) << f->unit % 64 & r.armed[f->unit / 64];
      r.dirty[f->unit / 64] |= unit & marks;
      read |= unit;
    }
    return read != 0;
  };
  bool read = markAll(plan.objFan.begin(obj), plan.objFan.end(obj));
  if (obj < plan.cellBase.size() && plan.cellBase[obj] != kNone32) {
    const uint32_t base = plan.cellBase[obj], first = c.elem == kNone32 ? base : base + c.elem;
    read |=
        markAll(plan.cellFan.begin(first), plan.cellFan.end(c.elem == kNone32 ? base + objects[obj].count - 1 : first));
  }
  r.sweepDirty |= read && marks;
  if (read || (cycle.active && obj < plan.unnamed.size() && plan.unnamed[obj]) || (c.element && sweepReads(obj)))
    requestSweep();
}

bool Kernel::sweepReads(uint32_t obj) {
  FanOut& f = netlist.fans[obj];
  if (f.swept != FanOut::kNotAsked) return f.swept == FanOut::kYes;
  auto some = [&](const Rows<Plan::Fan>& rows, uint32_t row) {
    return std::any_of(rows.begin(row), rows.end(row), [&](const Plan::Fan& r) { return !plan.units[r.unit].proc; });
  };
  bool reads = some(plan.objFan, obj);
  if (obj < plan.cellBase.size() && plan.cellBase[obj] != kNone32)
    for (uint32_t i = 0; i < objects[obj].count && !reads; ++i) reads = some(plan.cellFan, plan.cellBase[obj] + i);
  f.swept = reads ? FanOut::kYes : FanOut::kNo;
  return reads;
}

// An edge list occurred: its group or process runs, unless it already will (it is not waiting).
void Kernel::fire(uint32_t target) {
  PlanRun& r = planRun;
  if (woken_ && target < plan.groups.size()) {  // beside the groups that wait there
    if (!r.queued[target]) woken_->push_back(target);
    r.queued[target] = 1;
    return;
  }
  if (target >= plan.groups.size()) {
    if (r.queued[target] || !r.serial[target]) return;
    r.queued[target] = 1;
    schedule(now, {.kind = Event::RunExact, .a = target - static_cast<uint32_t>(plan.groups.size())});
    return;
  }
  if (segment_ && cycle.hide && !cycle.apart[target] && !cycle.queued && !program->numLeads && sched.idleNow()) {
    if (!r.queued[target]) direct_.push_back(target);
    r.queued[target] = 1;
    return;
  }
  const Plan::Group& g = plan.groups[target];
  const uint32_t first = g.batches.front().first, end = g.batches.back().first + g.batches.back().count;
  if (r.armedMembers[target] == end - first) {
    if (r.queued[target]) return;
    r.queued[target] = 1;
    schedule(now, {.kind = Event::RunGroup, .a = target});
    return;
  }
  for (uint32_t m = first; m < end; ++m) {  // time 0: some have not started
    if (!r.memberArmed[m]) continue;
    r.memberArmed[m] = 0;
    --r.armedMembers[target];
    ++r.starting;
    schedule(now, {.kind = Event::RunMember, .a = m, .b = target});
  }
}

// The body of `always @(...) body`, from after its event control to its end.
// `interpret`: not its machine code, which reads vals as it is (Kernel::touch).
void Kernel::runBody(uint32_t code, bool interpret, uint32_t pc) {
  Thread& th = *planRun.thread;
  th.code = code;
  th.pc = pc;
  th.tid = kNone32;
  th.state = ThreadState::Ready;
  curFrames = &th.frames;
  int status = 0;
  if (vd_code_fn fn = program && !interpret && code < program->numCodes ? program->codes[code] : nullptr) {
    status = fn(&hot, &th);
  } else {
    while (th.pc != 0 && !finished) {
      if (!step(th, kNone32)) break;
      if (statements > stepBudget) {
        status = 2;
        break;
      }
    }
  }
  curFrames = nullptr;
  if (status != 2 && !(statements > stepBudget && !finished)) return;
  reportNoProgress(codes[code].ins[std::min<size_t>(th.pc, codes[code].ins.size() - 1)].node);
  exitCode = 3;
  finished = true;
}

void Kernel::evalUnit(uint32_t unit) {
  const uint32_t number = netlist.units + unit;
  if (netlist.elements[number].form != Element::General) return evalSwept(number);
  const Plan::Unit& u = plan.units[unit];
  if (u.proc) {
    if (!afterForce_.empty()) std::erase(afterForce_, unit);
    if (!planRun.ran[unit]) firstRun(unit);
    runBody(processes[u.id].first);
    return;
  }
  const uint8_t often = unit < plan.queuedUnits || cycle.comps.empty() ? Netlist::kOften : Netlist::kKernels;
  if (uint8_t& times = netlist.elements[number].times; times < often && ++times == often && giveForm(number))
    return evalSwept(number);
  const ContAssign& a = assigns[u.id];
  if (plan.delays.on && !settled_ && (a.delays || pathDelayed(a))) return evalAssign(u.id);
  curScope = a.scope;
  curFrames = nullptr;
  if (lvals[a.lval].width > 64) return driveWide(a, evalVec(a.expr), kNone32, 0, true);
  driveUnit(a, lowPlanes(a.expr));
}

// The value of an assignment of the sweep, of at most 64 bits, reaches what it drives.
void Kernel::driveUnit(const ContAssign& a, Planes v) {
  const uint32_t width = lvals[a.lval].width;
  uint32_t pos = width;
  for (uint32_t d : a.drivers) {  // most significant first; each its own bits of its net
    const Driver& dr = drivers[d];
    pos -= dr.width;
    if (!objOverrides.empty() && driveHeld(d, LogicVec(width, v.a, v.b), pos)) continue;
    const uint32_t obj = rep(dr.obj), lo = static_cast<uint32_t>(dr.lo);  // (inside the net: Planner::assignOk)
    LogicVec& cur = objVal(obj, dr.elem);
    const Planes diff = differing(cur, lo, dr.width, {v.a >> pos, v.b >> pos});
    if (!(diff.a | diff.b)) continue;
    flipBits(cur, lo, dr.width, diff);
    changed(obj, {dr.elem, lo, diff.a | diff.b});
  }
}

// What an assignment of more than 64 bits drives (of one cell, or all): `tell` who reads it.
void Kernel::driveWide(const ContAssign& a, const LogicVec& value, uint32_t obj, uint32_t elem, bool tell) {
  uint32_t pos = lvals[a.lval].width;
  const LogicVec v = value.width() == pos ? value : lv::resize(value, pos, false);
  for (uint32_t d : a.drivers) {
    const Driver& dr = drivers[d];
    pos -= dr.width;
    const uint32_t o = rep(dr.obj);
    if (tell && !objOverrides.empty() && driveHeld(d, v, pos)) continue;
    if (obj != kNone32 && (o != obj || dr.elem != elem)) continue;
    LogicVec& cur = tell ? objVal(o, dr.elem) : vals[staticSlot_[o] + dr.elem];
    LogicVec next = cur;
    lv::assignPart(next, dr.lo, lv::select(v, pos, dr.width));
    if (next == cur) continue;
    cur = std::move(next);
    if (tell) changed(o, {dr.elem});
  }
}

void Kernel::runSweep() {
  PlanRun& r = planRun;
  r.sweepQueued = false;
  if (cycle.hide) {
    cycle.before.clear();
    ++cycle.epoch;
    return;
  }
  r.inSweep = true;
  const size_t from = plan.queuedUnits / 64;
  for (bool first = true; r.sweepDirty && !finished; first = false) {
    r.sweepDirty = false;
    if (!first) statements += 1000;  // a loop without delay that never settles is a runaway
    for (size_t w = from; w < r.dirty.size() && !finished; ++w)
      for (uint64_t ahead = ~uint64_t(0); (r.dirty[w] & ahead) && !finished;) {
        unsigned bit = static_cast<unsigned>(std::countr_zero(r.dirty[w] & ahead));
        r.dirty[w] &= ~(uint64_t(1) << bit);
        ahead = bit == 63 ? 0 : ~uint64_t(0) << (bit + 1);
        evalUnit(static_cast<uint32_t>(w * 64 + bit));
      }
    if (statements <= stepBudget) continue;
    for (size_t w = from; w < r.dirty.size() && !finished; ++w)
      if (r.dirty[w]) {
        const Plan::Unit& u = plan.units[w * 64 + static_cast<size_t>(std::countr_zero(r.dirty[w]))];
        reportNoProgress(u.proc ? codes[processes[u.id].first].ins[0].node : assigns[u.id].node);
        exitCode = 3;
        finished = true;
      }
  }
  r.inSweep = false;
}

// The system tasks that the next cycle of a component comes to in this process.
void Kernel::say(uint32_t member) {
  for (uint32_t i = cycle.says[member]; i < cycle.says[member + 1] && !finished; ++i) {
    const vd_say& s = program->says[i];
    const uint8_t* tile = cycle.state + cycle.comps[s.comp].at;
    if (!tile[s.on]) continue;
    if (s.pc == kNone32) return sayOnly(member);
    given_ = {s.given, reinterpret_cast<const uint64_t*>(tile + s.values)};
    execSysTask(codes[processes[plan.members[member]].first].ins[s.pc], nullptr);
  }
}

// A process that a component runs comes to system tasks in this cycle, which is still to be done: they are, with the
// values that its statements before them give its variables. What it writes with `<=` is the component's, and the
// variables get back what they had.
void Kernel::sayOnly(uint32_t member) {
  CycleRun& c = cycle;
  if (!c.hide) settleForReaders();
  Thread& th = *planRun.thread;
  const uint32_t savedThread = curThread, savedScope = curScope;
  th.code = processes[plan.members[member]].first;
  th.pc = 1;
  th.tid = kNone32;
  th.state = ThreadState::Ready;
  curFrames = &th.frames;
  c.dry = true;
  while (th.pc != 0 && !finished) {
    if (codes[th.code].ins[th.pc].op == SOp::AssignNB)
      ++th.pc;
    else if (!step(th, kNone32))
      break;
  }
  c.dry = false;
  for (size_t i = c.dryWrites.size(); i-- > 0;) vals[c.dryWrites[i].slot] = std::move(c.dryWrites[i].value);
  c.dryWrites.clear();
  th.scopes.clear();
  curFrames = nullptr, curThread = savedThread, curScope = savedScope;
}

void Kernel::planEvent(const Event& ev) {
  PlanRun& r = planRun;
  switch (ev.kind) {
    case Event::Sweep: sweepEvent(); return;
    case Event::RunGroup: groupEvent(ev.a); return;
    case Event::Cycle:
      if (!finished && ev.b == cycle.waits) cycleEvent();  // (else it is one that nobody waits for any more)
      return;
    case Event::RunMember:
      --r.starting;
      runBody(processes[plan.members[ev.a]].first);
      r.memberArmed[ev.a] = 1;
      ++r.armedMembers[ev.b];
      r.serial[ev.b] = ++waiterSerial;
      return;
    case Event::RunExact: {
      uint32_t target = static_cast<uint32_t>(plan.groups.size()) + ev.a;
      runBody(processes[plan.exact[ev.a]].first);
      r.queued[target] = 0;
      r.serial[target] = ++waiterSerial;
      return;
    }
    case Event::Arm: {
      uint32_t place = plan.placeOf[ev.a];
      --r.unarmed;
      switch (plan.mode[ev.a]) {
        case Plan::Mode::Sweep: r.armed[place >> 6] |= uint64_t(1) << (place & 63); return;
        case Plan::Mode::Exact: r.serial[plan.groups.size() + place] = ++waiterSerial; return;
        case Plan::Mode::Group:
          for (uint32_t g = 0; g < plan.groups.size(); ++g) {
            if (place >= plan.groups[g].batches.back().first + plan.groups[g].batches.back().count) continue;
            r.memberArmed[place] = 1;
            if (r.armedMembers[g]++ == 0) r.serial[g] = ++waiterSerial;
            return;
          }
          return;
        default: return;
      }
    }
    default: return;
  }
}

}  // namespace vams::dig
