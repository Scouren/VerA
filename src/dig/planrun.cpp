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
  hot.dirty = nullptr;
  hot.sweepDirty = 0;
  if (!plan.on) return;
  PlanRun& r = planRun;
  const size_t targets = plan.groups.size() + plan.exact.size();
  r.dirty.assign(plan.units.size() / 64 + 2, 0);
  r.armed.assign(r.dirty.size(), 0);
  r.memberArmed.assign(plan.members.size(), 0);
  r.queued.assign(targets, 0);
  r.armedMembers.assign(plan.groups.size(), 0);
  r.serial.assign(targets, 0);
  hot.dirty = r.dirty.data();
  for (uint32_t u = 0; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && (!plan.units[u].proc || plan.units[u].id >= plan.made)) r.armed[u >> 6] |= uint64_t(1) << (u & 63);
  r.ran.assign(plan.units.size(), 1);
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && plan.units[u].proc && plan.units[u].id < plan.made) r.ran[u] = 0, ++r.unran;
  for (uint32_t i = 0; i < plan.mode.size() && i < plan.made; ++i) r.unarmed += plan.mode[i] != Plan::Mode::Thread;
  r.last.assign(objects.size(), 0);
  for (uint32_t o = 0; o < objects.size(); ++o)
    for (const Plan::Sense* s = plan.senses.begin(o); s != plan.senses.end(o); ++s)
      if (s->edge) r.last[o] = static_cast<uint8_t>(objVal(o, 0).bit(0));
  r.generated = program && program->numSweeps;
  if (planThread_.empty()) planThread_.emplace_back();
  r.thread = &planThread_.front();
  startCycles();
  // What the plan watches is not watched one by one.
  for (std::vector<Watch>& ws : watchers) std::erase_if(ws, [&](const Watch& w) { return w.kind == Watch::Assign && plan.swept[w.id]; });
}

// The clocked processes that the plan has made of primitives run once at time 0 (they look at what has changed since before it), then wait.
void Kernel::startMade() {
  PlanRun& r = planRun;
  for (uint32_t i = plan.made; plan.on && i < plan.mode.size(); ++i) {
    Event ev;
    const uint32_t place = plan.placeOf[i];
    if (plan.mode[i] == Plan::Mode::Group) {
      uint32_t g = 0;
      while (place >= plan.groups[g].batches.back().first + plan.groups[g].batches.back().count) ++g;
      ev.kind = Event::RunMember, ev.a = place, ev.b = g;
      ++r.starting;
    } else if (plan.mode[i] == Plan::Mode::Exact) {
      ev.kind = Event::RunExact, ev.a = place;
      r.queued[plan.groups.size() + place] = 1;
    } else {
      continue;
    }
    schedule(0, std::move(ev), 0);
  }
}

void Kernel::planMissed(uint32_t obj) {
  std::fprintf(stderr, "vamsc: internal error: digital plan: `%s` is watched but not in Plan::observed\n", std::string(symText(objects[obj].name)).c_str());
  std::abort();
}

void Kernel::requestSweep() {
  if (planRun.sweepQueued || planRun.inSweep) return;
  planRun.sweepQueued = true;
  if (segment_ && cycle.hide && sched.idleNow()) {
    direct_.push_back(kNone32);
    return;
  }
  Event ev;
  ev.kind = Event::Sweep;
  schedule(now, std::move(ev), 0);
}

void Kernel::mark(uint32_t unit) {
  uint64_t bit = uint64_t(1) << (unit & 63);
  if (!(planRun.armed[unit >> 6] & bit)) return;
  if (cycle.hide && unit >= plan.queuedUnits) {
    if (!planRun.unran || !cycle.wakes[unit]) return requestSweep();   // evaluated when somebody looks (Kernel::touch)
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      if (cycle.comps[i].in) leaveCycles(i);   // an `always` block that has never run is about to: in the sweep
  }
  if (unit >= plan.queuedUnits) {
    planRun.dirty[unit >> 6] |= bit;
    hot.sweepDirty = 1;
    requestSweep();
  } else if (!(planRun.dirty[unit >> 6] & bit)) {
    planRun.dirty[unit >> 6] |= bit;
    Event ev;
    ev.kind = Event::EvalUnit;
    ev.a = unit;
    schedule(now, std::move(ev), 0);
  }
}

void Kernel::markReaders(uint32_t obj, uint32_t elem, uint64_t mask) {
  for (const Plan::Fan *f = plan.objFan.begin(obj), *e = plan.objFan.end(obj); f != e; ++f)
    if (f->mask & mask) mark(f->unit);
  if (cycle.active && obj < plan.unnamed.size() && plan.unnamed[obj]) requestSweep();
  if (obj < plan.cellBase.size() && plan.cellBase[obj] != kNone32) {
    uint32_t row = plan.cellBase[obj], n = 1;
    if (elem == kNone32) n = objects[obj].count;
    else row += elem;
    for (uint32_t i = row; i < row + n; ++i)
      for (const Plan::Fan *f = plan.cellFan.begin(i), *e = plan.cellFan.end(i); f != e; ++f)
        if (f->mask & mask) mark(f->unit);
  }
}

// An edge list occurred: its group or process runs, unless it already will (it is not waiting).
void Kernel::fire(uint32_t target) {
  PlanRun& r = planRun;
  if (woken_ && target < plan.groups.size()) {   // beside the groups that wait there
    if (!r.queued[target]) woken_->push_back(target);
    r.queued[target] = 1;
    return;
  }
  Event ev;
  if (target >= plan.groups.size()) {
    if (r.queued[target] || !r.serial[target]) return;
    r.queued[target] = 1;
    ev.kind = Event::RunExact;
    ev.a = target - static_cast<uint32_t>(plan.groups.size());
    schedule(now, std::move(ev), 0);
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
    ev.kind = Event::RunGroup;
    ev.a = target;
    schedule(now, std::move(ev), 0);
    return;
  }
  for (uint32_t m = first; m < end; ++m) {   // time 0: some have not started
    if (!r.memberArmed[m]) continue;
    r.memberArmed[m] = 0;
    --r.armedMembers[target];
    Event one;
    one.kind = Event::RunMember;
    one.a = m;
    one.b = target;
    ++r.starting;
    schedule(now, std::move(one), 0);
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
  const Plan::Unit& u = plan.units[unit];
  if (u.proc) {
    if (!afterForce_.empty()) std::erase(afterForce_, unit);
    if (!planRun.ran[unit]) firstRun(unit);
    runBody(processes[u.id].first);
    return;
  }
  const ContAssign& a = assigns[u.id];
  curScope = a.scope;
  curFrames = nullptr;
  if (lvals[a.lval].width > 64) return driveWide(a, evalNarrow(a.expr), kNone32, 0, true);
  LogicVec v = evalNarrow(a.expr);
  uint64_t va = v.a()[0], vb = v.b()[0];
  uint32_t pos = lvals[a.lval].width;
  for (uint32_t d : a.drivers) {   // most significant first; each its own bits of its net
    const Driver& dr = drivers[d];
    pos -= dr.width;
    if (!objOverrides.empty() && driveHeld(d, v, pos)) continue;
    const uint64_t m = dr.width >= 64 ? ~uint64_t(0) : (uint64_t(1) << dr.width) - 1;
    const uint32_t obj = rep(dr.obj);
    LogicVec& cur = objVal(obj, dr.elem);
    if (!cur.isInline()) {
      LogicVec next = cur;
      lv::assignPart(next, dr.lo, lv::select(lv::resize(v, lvals[a.lval].width, false), pos, dr.width));
      if (next == cur) continue;
      cur = std::move(next);
      changed(obj, dr.elem);
      continue;
    }
    uint64_t na = (cur.a()[0] & ~(m << dr.lo)) | ((va >> pos & m) << dr.lo), nb = (cur.b()[0] & ~(m << dr.lo)) | ((vb >> pos & m) << dr.lo);
    uint64_t diff = (na ^ cur.a()[0]) | (nb ^ cur.b()[0]);
    if (!diff) continue;
    cur.a()[0] = na;
    cur.b()[0] = nb;
    changed(obj, dr.elem, diff);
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
    if (tell) changed(o, dr.elem);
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
  for (bool first = true; hot.sweepDirty && !finished; first = false) {
    hot.sweepDirty = 0;
    if (!first) statements += 1000;   // a loop without delay that never settles is a runaway
    if (r.generated && !r.kept && !r.unarmed && objOverrides.empty() && afterForce_.empty()) {
      for (uint32_t i = 0; i < program->numSweeps && !finished; ++i) program->sweeps[i](&hot);
    } else {
      for (size_t w = from; w < r.dirty.size() && !finished; ++w)
        for (uint64_t ahead = ~uint64_t(0); (r.dirty[w] & ahead) && !finished;) {
          unsigned bit = static_cast<unsigned>(std::countr_zero(r.dirty[w] & ahead));
          r.dirty[w] &= ~(uint64_t(1) << bit);
          ahead = bit == 63 ? 0 : ~uint64_t(0) << (bit + 1);
          evalUnit(static_cast<uint32_t>(w * 64 + bit));
        }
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

// The processes of a group that has been woken, but for those that a component runs; of these only what they print.
void Kernel::runMembers(uint32_t group) {
  // The components' writes wake somebody only through logic: their place is after those of the processes that wake somebody at once.
  if (!program || !program->numLeads) queueCycle();
  for (const Plan::Batch& b : plan.groups[group].batches) {
    if (!b.alone) queueCycle();
    for (uint32_t m = b.first; m < b.first + b.count && !finished; ++m)
      if (!cycleTook(m)) cycle.group = group, cycle.turn = m, runBody(processes[plan.members[m]].first), cycle.group = kNone32;
      else if (!cycle.says.empty() && cycle.says[m] != cycle.says[m + 1]) say(m);
  }
  queueCycle();
}

// The system tasks that the next cycle of a component comes to in this process.
void Kernel::say(uint32_t member) {
  for (uint32_t i = cycle.says[member]; i < cycle.says[member + 1] && !finished; ++i) {
    const vd_say& s = program->says[i];
    const uint8_t* tile = cycle.state + cycle.comps[s.comp].at;
    if (!tile[s.on]) continue;
    if (s.pc == kNone32) return sayOnly(member);
    given_.clear();
    for (uint32_t j = 0; j < s.numArgs; ++j) {
      const uint32_t* a = s.args + 4 * size_t(j);
      const size_t bytes = a[3] <= 8 ? 1 : a[3] <= 16 ? 2 : a[3] <= 32 ? 4 : 8 * ((size_t(a[3]) + 63) / 64);
      LogicVec v(a[3]);
      std::memcpy(v.a(), tile + a[1], bytes);
      std::memcpy(v.b(), tile + a[2], bytes);
      given_.emplace_back(a[0], std::move(v));
    }
    execSysTask(codes[processes[plan.members[member]].first].ins[s.pc], nullptr);
    given_.clear();
  }
}

// A process that a component runs comes to system tasks in this cycle, which is still to be done: they are, with the values that
// its statements before them give its variables. What it writes with `<=` is the component's, and the variables get back what they had.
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
    if (codes[th.code].ins[th.pc].op == SOp::AssignNB) ++th.pc;
    else if (!step(th, kNone32)) break;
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
    case Event::Sweep:
      if (plan.late && !finished) {   // groups that were woken go first
        bool some = r.starting != 0;
        for (uint32_t g = 0; g < plan.groups.size(); ++g) some = some || (r.queued[g] && !plan.groups[g].derived);
        if (some && !woken_) {
          Event again;
          again.kind = Event::Sweep;
          return schedule(now, std::move(again), 0);
        }
      }
      // The cycle that waits has older inputs than a clock that hangs on them must have, or than logic that looks now or not at all.
      if (const bool now1 = cycle.waits && cycle.listed; cycle.queued && (cycle.hide || now1))
        for (uint32_t i = 0; i < cycle.comps.size(); ++i)
          if (cycle.comps[i].in && ((program->components[i].flow & 4) || now1) && !loadExternal(i, true, true)) {
            leaveCycles(i);   // (all of them: a design with such a clock is one component)
            return runSweep();
          }
      if (cycle.queued) cycle.netLater = true;
      else if (cycle.active) loadNets();
      runSweep();
      if (cycle.hide)
        fireWoken(ownEdges(2));
      if (std::exchange(cycle.afterSweep, false))
        for (uint32_t i = 0; i < cycle.comps.size(); ++i)
          if (CycleRun::Component& x = cycle.comps[i]; !x.in && !x.wait && !enterCycles(i) && !cycle.afterSweep) x.wait = x.backoff, x.backoff = std::min<uint64_t>(x.backoff * 2, 1024);
      return;
    case Event::EvalUnit:
      r.dirty[ev.a >> 6] &= ~(uint64_t(1) << (ev.a & 63));
      evalUnit(ev.a);
      return;
    case Event::RunGroup: {
      cycleGroup(ev.a);   // the components take most of the processes
      runMembers(ev.a);
      r.queued[ev.a] = 0;
      r.serial[ev.a] = ++waiterSerial;
      return;
    }
    case Event::Cycle:
      if (!finished && ev.b == cycle.waits) cycleEvent();   // (else it is one that nobody waits for any more)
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
