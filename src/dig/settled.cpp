// A design with delays of its own (`assign #1`, module paths, timing checks: Plan::delays) in its component kernels,
// which know no delays.
//
// On the event queue every delayed assignment is an event, and that is how such a design runs whenever somebody might
// see a change on its way. But most benches change something, wait, and look when all is over. So while the threads
// sleep long enough, a step is done at once: the clocked processes take what was there before the change
// (plan_delays.cpp has made sure that this is what they would find), and the logic gets the value it will have in the
// end. A step for which there is no time is left to the events, from the state before it: `unsettle` gives the module
// paths and the timing checks what they would remember by then, that everything has been as it is for long.
#include <algorithm>
#include <bit>

#include "vams/dig/kernel.h"

namespace vams::dig {

// Whether the kernels can take the design now, as nothing is on its way and nobody watches.
bool Kernel::settles() {
  if (!program || finished || vpiOn || cycle.comps.empty() || program->numLeads || monitor.active ||
      !fmonitors.empty() || dumping() || !dumpPorts.empty() || !objOverrides.empty() || !afterForce_.empty())
    return false;
  const PlanRun& r = planRun;
  if (r.unarmed || r.starting || r.sweepDirty || r.sweepQueued || now <= movedAt_ + plan.delays.quiet) return false;
  if (std::ranges::any_of(r.queued, [](uint8_t q) { return q != 0; })) return false;
  for (uint32_t i = 0; i < program->numComponents; ++i)  // (the kernel must not refuse a cycle once a clock has moved)
    if (program->components[i].edges && program->components[i].check) return false;
  for (uint32_t g = 0; g < plan.groups.size(); ++g)  // (a process beside the kernels runs when its clock moves)
    if (plan.groups[g].derived && cycle.apart[g]) return false;
  bool idle = true;
  sched.forEachPending([&](uint64_t, const Event& ev) { idle = idle && ev.kind == Event::Resume; });
  return idle;
}

// A thread is about to go on: nothing of this time step is done yet.
void Kernel::enterSettled() {
  if (cycle.comps.empty()) return;
  if (settleWait_) return void(--settleWait_);
  bool in = settles();
  if (in) {
    settled_ = true;
    for (uint32_t i = 0; i < cycle.comps.size() && in; ++i) in = enterCycles(i) && loadExternal(i, false, false);
    if (!in) {
      leaveAll();
      settled_ = false;
    }
  }
  if (in) {
    settleBackoff_ = 1;
    return;
  }
  settleWait_ = settleBackoff_;
  settleBackoff_ = std::min(settleBackoff_ * 2, 64u);
}

// The threads have stopped, and nothing happens for a while: what they have changed (cycle.before) and woken (direct_)
// is done, to the end. False: it cannot be done so, and nothing is.
bool Kernel::settledStep() {
  using Delays = Plan::Delays;
  CycleRun& c = cycle;
  uint64_t next;
  if (!c.hide || !sched.idleNow() || dumping() || monitor.active || (sleep_ && sleep_ <= plan.delays.reach) ||
      (sched.nextAfterNow(next) && next - now <= plan.delays.reach))
    return false;
  uint32_t woken = 0;
  bool logicFirst = false;  // an input was changed before the clock
  for (uint32_t g : direct_) {
    if (g == kNone32)
      logicFirst = !woken;
    else if (g < (plan.wide() ? 31u : 32u))
      woken |= 1u << g;
    else
      return false;
  }
  uint32_t clocks = 0, roots = 0;
  for (const CycleRun::Before& b : c.before) {
    const uint8_t root = plan.delays.root[b.obj];
    clocks += root & Delays::kClock, roots |= root;
    if ((root & Delays::kClock) && (b.value.hasUnknown() || vals[b.slot].hasUnknown())) return false;
  }
  if (clocks > 1 || ((roots & Delays::kEarly) && ((roots & Delays::kOverLogic) || (woken && logicFirst)))) return false;
  const uint32_t apart = woken & plan.apart;
  if (apart & (apart - 1)) return false;  // (step_order.h: clashes)
  // The clock first, with everything else as it was, then the rest.
  std::vector<CycleRun::Before> others;
  if (clocks)
    for (const CycleRun::Before& b : c.before)
      if (!(plan.delays.root[b.obj] & Delays::kClock)) others.push_back(b);
  // What is no number is not loaded, and once the clock has moved it is too late to say so.
  if (std::ranges::any_of(others, [&](const CycleRun::Before& b) { return vals[b.slot].hasUnknown(); }))
    for (uint32_t i = 0; i < c.comps.size(); ++i)
      if (!loadExternal(i, true, false)) return false;
  auto swapOthers = [&] {
    for (CycleRun::Before& b : others) std::swap(vals[b.slot], b.value);
  };
  for (uint32_t i = 0; i < c.comps.size(); ++i)
    if (!loadExternal(i, false, false)) return false;
  swapOthers();
  const bool good = wakeSettled(woken);
  swapOthers();
  if (!good) return false;
  for (uint32_t i = 0; i < c.comps.size(); ++i) loadExternal(i, true, false);
  for (uint32_t g : direct_)
    if (g != kNone32) planRun.queued[g] = 0, planRun.serial[g] = ++waiterSerial;
  direct_.clear();
  c.before.clear();
  planRun.sweepQueued = false;
  c.stale = true;
  ++c.epoch, ++c.single;
  return true;
}

// A clock has moved: the groups it wakes itself (`woken`), and over logic, take their cycle.
bool Kernel::wakeSettled(uint32_t woken) {
  for (uint32_t i = 0; i < cycle.comps.size(); ++i) {
    const uint32_t mine = woken & program->components[i].groups;
    if (!loadExternal(i, true, false) || (mine && cycleAllowed(i, mine) != 1)) return false;
  }
  woken |= ownEdges(2);
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (const uint32_t mine = woken & program->components[i].groups) runCycles(i, 1, mine);
  return true;
}

// The components are about to leave, and vals has everything as it was before this time step. The delayed assignments,
// the module paths and the timing checks get to know what they have not been told.
void Kernel::unsettle() {
  settled_ = false;
  curFrames = nullptr;
  const uint32_t scope = curScope;
  for (uint32_t id = 0; id < assigns.size(); ++id) {
    ContAssign& a = assigns[id];
    if (a.collapsed || !(a.delays || pathDelayed(a))) continue;
    curScope = a.scope;
    a.last = lv::resize(evalNarrow(a.expr), lvals[a.lval].width, false);
    a.driven = a.last, a.hasLast = true;
    ++a.generation;
    if (netlist.ofAssign[id] != kNone32) takePending(netlist.ofAssign[id]);
    a.pathBits.assign(a.last.width(), PathBit{});
  }
  for (PathRt& p : paths) {
    curScope = p.scope;
    for (size_t i = 0; i < p.srcExprs.size(); ++i) p.srcLast[i] = evalVec(p.srcExprs[i]);
    std::fill(p.srcTime.begin(), p.srcTime.end(), 0);
  }
  for (TimingCheckRt& t : timingChecks) {
    curScope = t.scope;
    t.lastRef = evalVec(t.refExpr), t.seenRef = true;
    if (t.dataExpr != kNone32) t.lastData = evalVec(t.dataExpr), t.seenData = true;
  }
  curScope = scope;
}

}  // namespace vams::dig
