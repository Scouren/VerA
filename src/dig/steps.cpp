// A time step's work on the event queue where the logic, the groups of clocked processes and the components' cycle
// meet: the events of step_order.h's order (sweepEvent, groupEvent, cycleEvent), and what they do to a component:
// whether it takes its processes of a group, which inputs it goes by, when its cycle comes. The kernels themselves are
// run by cycle.cpp.
#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

#include "vams/dig/kernel.h"
#include "vams/dig/step_order.h"

namespace vams::dig {

// step_order.h: a time step's work done at once, on the event queue.
struct KernelStep {
  using Bool = bool;
  Kernel& k;
  std::vector<uint32_t>* woken =
      nullptr;  // Kernel::runDirect: where groups go that are woken; the cycle needs no event

  template <class Fn>
  void when(bool c, Fn&& then) {
    if (c) then();
  }
  template <class Then, class Else>
  void either(bool c, Then&& then, Else&& other) {
    c ? then() : other();
  }

  bool cycleIsToCome() const { return k.cycle.queued; }
  void keepOlderNets() { k.cycle.netLater = true; }
  void takeNets() {
    if (k.cycle.active) k.loadNets();
  }
  void settle() { k.runSweep(); }
  void fireOwnClocks(OwnClocks which) {
    if (which == kVariables || k.cycle.hide)
      k.fireWoken(k.ownEdges(which));  // (a design with such a net is one component)
  }

  bool clockIsMade(uint32_t g) const { return k.plan.groups[g].derived; }
  void settleIfAsked() {
    if (k.planRun.sweepQueued) k.sweepEvent(woken);
  }
  void takeInputs(uint32_t g) { k.cycleGroup(g, woken != nullptr); }
  bool kernelsWakeSomebody() const { return k.program && k.program->numLeads; }
  void queueCycle() { k.queueCycle(); }
  template <class Fn>
  void eachMember(uint32_t g, Fn&& fn) {
    if (k.cycle.hide && k.cycle.says.empty() && !k.cycle.apart[g])
      return;  // the kernels have them all, and none prints
    for (const Plan::Batch& b : k.plan.groups[g].batches)
      for (uint32_t m = b.first; m < b.first + b.count && !k.finished; ++m) fn(m, b.alone);
  }
  void runMember(uint32_t g, uint32_t m) {
    CycleRun& c = k.cycle;
    if (k.cycleTook(m)) {  // of these only what they print
      if (!c.says.empty() && c.says[m] != c.says[m + 1]) k.say(m);
      return;
    }
    c.group = g, c.turn = m;
    k.runBody(k.processes[k.plan.members[m]].first);
    c.group = kNone32;
  }
  void waitAgain(uint32_t g) {
    k.planRun.queued[g] = 0;
    k.planRun.serial[g] = ++k.waiterSerial;
  }

  // The cycle. `watched`: somebody else has something to do in this time step.
  bool watched = false;
  static bool no(bool c) { return !c; }
  bool nothingElse() {
    CycleRun& c = k.cycle;
    // Who runs before the next sweep would see the state of before this cycle, and the logic after it: not later than
    // now.
    watched = !k.sched.idleNow() || kernelsWakeSomebody() || (c.listed && !c.hide);
    for (const CycleRun::Component& x : c.comps) watched = watched || x.asksLate;  // what its own clocks wake may print
    // The groups that the design's own clocks wake are later than that: what a bench has written since is theirs to
    // see.
    for (uint32_t i = 0; i < c.comps.size() && !watched; ++i)
      if (c.comps[i].pending && (k.program->components[i].flow & vd_component::kOwnClocks))
        watched = c.netLater || k.planRun.sweepDirty || !k.loadExternal(i, false, true);
    // ... and what they write with `<= #d` comes at its time, where anything happens before that.
    watched = watched || (c.delay && !k.cycleMayBeEarly());
    return !watched &&
           k.program->numMembers == k.plan.members.size();  // (else a process of a group runs beside the kernels)
  }
  void runKernels(bool alone) {
    CycleRun& c = k.cycle;
    if (watched && !c.hide) k.settleForReaders();
    ++c.single;
    for (uint32_t i = 0; i < c.comps.size(); ++i)
      if (std::exchange(c.comps[i].pending, false)) k.runCycles(i, 1, c.comps[i].fired, !alone);
    c.stale = true;
    ++c.epoch;
  }
  void tellWaiters() {
    k.settleLeads();
    if (watched && !k.cycle.hide) k.settleCycles();
  }
  bool keptOlderNets() const { return std::exchange(k.cycle.netLater, false); }
  void takeSettledNets() { k.loadNets(); }
  void queueLogicForNets() {
    for (uint32_t i = 0; i < k.cycle.comps.size(); ++i)
      if (k.cycle.comps[i].in && (k.program->components[i].flow & vd_component::kOwnNets)) return k.requestSweep();
  }

 private:
  using CycleRun = Kernel::CycleRun;
};

// The event of the logic.
void Kernel::sweepEvent(std::vector<uint32_t>* woken) {
  if (settled_) leaveAll();
  if (plan.late && !finished &&
      !(cycle.hide && woken)) {  // logic that writes with `<=`: the groups that were woken go first
    bool some = planRun.starting != 0;
    for (uint32_t g = 0; g < plan.groups.size(); ++g) some = some || (planRun.queued[g] && !plan.groups[g].derived);
    if (some) return queueSweep();
  }
  woken_ = cycle.hide ? woken : nullptr;
  // The cycle that waits has older inputs than a clock that hangs on them must have, or than logic that looks now or
  // not at all.
  const bool looksNow = cycle.waits && cycle.listed;
  bool left = false;
  if (cycle.queued && (cycle.hide || looksNow))
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      if (cycle.comps[i].in && ((program->components[i].flow & vd_component::kOwnNets) || looksNow) &&
          !loadExternal(i, true, true)) {
        cycle.netLater = true;  // (Kernel::runPendingInCells: those that wait go by the older nets)
        leaveCycles(i);
        left = true;
      }
  if (left) {
    cycle.netLater = cycle.active != 0;  // who has stayed takes the newer nets after the cycle
    runSweep();
    woken_ = nullptr;
    return;
  }
  KernelStep step{*this};
  logicSettles(step);
  woken_ = nullptr;
  if (!std::exchange(cycle.afterSweep, false)) return;
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (CycleRun::Component& x = cycle.comps[i]; !x.in && !x.wait && !enterCycles(i) && !cycle.afterSweep) x.pause();
}

// Group g has been woken.
void Kernel::groupEvent(uint32_t g, std::vector<uint32_t>* woken) {
  if (settled_) leaveAll();
  KernelStep step{*this, woken};
  groupRuns(step, g);
}

// The components' cycle, unless it is still to wait for the delay of what it writes, or they have left meanwhile.
void Kernel::cycleEvent() {
  if (cycle.delay && !cycle.waits && cycleWaits()) return;
  cycle.waits = 0;
  cycle.queued = false;
  if (std::ranges::none_of(cycle.comps, &CycleRun::Component::pending)) {
    if (std::exchange(cycle.netLater, false) && cycle.active) loadNets();
    return;
  }
  KernelStep step{*this};
  cycleRuns(step);
}

// A group ran. The components that take their processes in it compute their cycle in the Nba
// region; the processes of the others (Component::in false) run on vals now.
void Kernel::cycleGroup(uint32_t group, bool direct) {
  if (cycle.comps.empty() || plan.delays.on) return;  // (settledStep)
  bool any = false;
  if (cycle.waits) {  // a cycle still waits for its delay, and this one would see its registers as they are, or go
                      // together with it
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      if (cycle.comps[i].pending) leaveCycles(i);
    cycle.waits = 0, cycle.queued = false;
    if (std::exchange(cycle.netLater, false) && cycle.active) loadNets();
  }
  for (uint32_t i = 0; i < cycle.comps.size(); ++i) {
    CycleRun::Component& x = cycle.comps[i];
    if (!(program->components[i].groups >> plan.bitOf(group) & 1)) continue;
    if (!x.in) {
      if (std::exchange(x.tried, now + 1) == now + 1)
        continue;  // once a time step, before one of its groups has run on vals
      if (x.wait) {
        --x.wait;
        continue;
      }
      if (!enterCycles(i)) {
        if (cycle.afterSweep) continue;
        x.pause();
        continue;
      }
    }
    const uint32_t bit = groupBit(i, group), before = x.pending ? x.fired : 0, fired = before | bit;
    const bool late = before & clashes(plan.bitOf(group), program->components[i].ordered, plan.apart);
    // The logic has settled anew while the cycle of a group that ran before waits: this one goes by it.
    const bool loaded = (!cycle.netLater || loadExternal(i, true, x.pending)) && loadExternal(i, false, x.pending);
    if (late || !loaded ||
        !cycleAllowed(i, asks(i) ? bit : fired)) {  // an x, or other values than the groups that already ran have seen:
                                                    // vals is right for those that still run
      cycle.stopped += loaded;
      dropBit(i, group);
      leaveCycles(i);
      continue;
    }
    x.fired = fired;
    if (!x.pending) x.firedAt = now;
    x.pending = any = true;
    if (++x.runs % 64 == 0) {
      x.backoff = 1;
      lookForUnknown(i);
    }
  }
  if (program->numLeads) {  // all that lead to watched variables, or none
    uint32_t in = kNone32;
    bool out = false;
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      if (cycle.comps[i].leads) cycle.comps[i].in ? void(in = i) : void(out = true);
    if (out && in != kNone32) {
      for (uint32_t i = 0; i < cycle.comps.size(); ++i)
        if (cycle.comps[i].leads && cycle.comps[i].in && !dropBit(i, group))
          cycle.comps[i].fired &= ~(1u << plan.bitOf(group));  // this group runs on vals: it is about to
      leaveCycles(in);
    }
  }
  if (cycle.hide) cycle.fresh |= 1u << plan.bitOf(group);
  if (any && !cycle.queued && !direct)
    cycle.due = true;  // (groupRuns: the processes whose writes wake somebody come before)
  if (any) cycle.queued = true;
}

void Kernel::queueCycle() {
  if (!std::exchange(cycle.due, false)) return;
  schedule(now, {.kind = Event::Cycle}, sim::Region::Nba);
}

uint32_t Kernel::groupBit(uint32_t i, uint32_t group) {
  if (!plan.wide() || group < 31) return 1u << group;
  uint64_t w;
  uint8_t* p = cycle.state + cycle.comps[i].at + program->components[i].wokenAt + 8 * size_t((group - 31) / 64);
  std::memcpy(&w, p, 8);
  w |= uint64_t(1) << (group - 31) % 64;
  std::memcpy(p, &w, 8);
  return 1u << 31;
}
bool Kernel::dropBit(uint32_t i, uint32_t group) {
  if (!plan.wide() || group < 31) return false;
  uint8_t* p = cycle.state + cycle.comps[i].at + program->components[i].wokenAt;
  bool some = false;
  for (uint32_t n = 31; n < plan.groups.size(); n += 64, p += 8) {
    uint64_t w;
    std::memcpy(&w, p, 8);
    if (group >= n && group < n + 64) w &= ~(uint64_t(1) << (group - n));
    std::memcpy(p, &w, 8);
    some = some || w;
  }
  return some;
}
void Kernel::fireWoken(uint32_t mask) {
  for (uint32_t m = plan.wide() ? mask & ~(1u << 31) : mask; m; m &= m - 1)
    fire(static_cast<uint32_t>(std::countr_zero(m)));
  if (!plan.wide() || !(mask >> 31)) return;
  std::vector<uint32_t> woken;
  for (uint32_t i = 0; i < cycle.comps.size(); ++i) {
    if (!program->components[i].wokenAt) continue;
    uint8_t* p = cycle.state + cycle.comps[i].at + program->components[i].wokenAt;
    for (uint32_t n = 31; n < plan.groups.size(); n += 64, p += 8) {
      uint64_t w;
      std::memcpy(&w, p, 8);
      std::memset(p, 0, 8);
      for (; w; w &= w - 1) woken.push_back(n + static_cast<uint32_t>(std::countr_zero(w)));
    }
  }
  for (uint32_t g : woken) fire(g);
}

// The groups that the design's own clocks wake now, by their variables (1), nets (2) or both.
uint32_t Kernel::ownEdges(uint32_t which) {
  uint32_t woken = 0;
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (const vd_component& c = program->components[i]; cycle.comps[i].in && c.edges)
      woken |= static_cast<uint32_t>(c.edges(cycle.state + cycle.comps[i].at, cycle.uniforms, 1, which, 0));
  return woken;
}

// Whether nothing happens before all that a cycle writes has come, also by the clocks that it makes itself. (sleep_: the
// thread that has just stopped goes on then.)
bool Kernel::cycleMayBeEarly() const {
  const CycleRun& c = cycle;
  uint64_t next;
  return c.mayEarly && !dumping() && sched.idleNow() && (!sched.nextAfterNow(next) || next > now + c.delay) &&
         (!sleep_ || sleep_ > c.delay);
}

// Whether the cycle has to wait for the delay of what it writes: something happens before that. (Components whose
// groups have different delays leave then.)
bool Kernel::cycleWaits() {
  CycleRun& c = cycle;
  uint64_t least = UINT64_MAX, most = 0;
  auto delays = [&](const CycleRun::Component& x, uint64_t& low, uint64_t& high) {
    for (uint32_t g = 0; g < plan.groups.size(); ++g)
      if (x.fired >> plan.bitOf(g) & 1)
        low = std::min(low, plan.groups[g].delay), high = std::max(high, plan.groups[g].delay);
  };
  for (const CycleRun::Component& x : c.comps)
    if (x.pending) delays(x, least, most);
  if (!most || cycleMayBeEarly()) return false;
  if (least != most) {  // those without a delay go on
    for (uint32_t i = 0; i < c.comps.size(); ++i) {
      uint64_t low = UINT64_MAX, high = 0;
      if (c.comps[i].pending) delays(c.comps[i], low, high);
      if (high) leaveCycles(i);
    }
    return false;
  }
  c.waits = ++c.waitSerial ? c.waitSerial : ++c.waitSerial;
  schedule(now + most, {.kind = Event::Cycle, .b = c.waits}, sim::Region::Nba);
  return true;
}

// The combinational logic has settled: what it read from outside, for the kernels.
void Kernel::loadNets() {
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (cycle.comps[i].in && !loadExternal(i, true, false)) leaveCycles(i);
}

}  // namespace vams::dig
