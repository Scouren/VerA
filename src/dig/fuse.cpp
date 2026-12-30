// The threads of a bench as one function (vd_fusion, src/backend/digital_fuse.h): into it with what
// the event queue holds, and back. It can run when every thread that has not ended waits for a time,
// or at an event control on variables that only those threads write, all components are in their
// kernels, and nothing else is scheduled. The queue is empty while it runs.
#include <algorithm>
#include <memory>

#include "vams/dig/fuse.h"

namespace vams::dig {

// Thread `tid` is about to go on. The thread that does in the end (at its pc), or kNone32.
uint32_t Kernel::fuse(uint32_t tid) {
  if (fuseWait_) return --fuseWait_, tid;
  auto refuse = [&] {
    fuseWait_ = fuseBackoff_;
    fuseBackoff_ = std::min(fuseBackoff_ * 2, 1024u);
    return tid;
  };
  const vd_fusion& p = *program->fusion;
  CycleRun& c = cycle;
  if (!fuse_) {
    fuse_ = std::make_shared<vd_fuse>();
    fuseTask_.assign(codes.size(), 0);
    for (uint32_t t = p.numTasks; t-- > 0;) fuseTask_[processes[p.tasks[7 * t]].first] = t + 1;
    fuseBlocks_.assign(codes.size(), {});
    for (uint32_t c = 0; c < codes.size(); ++c)
      for (uint32_t pc = 0; fuseTask_[c] && pc < codes[c].ins.size(); ++pc)
        if (codes[c].ins[pc].op == SOp::ScopeEnter) fuseBlocks_[c].push_back(pc);
  }
  endQuiet();
  if (!free_ || finished || vpiOn || monitor.active || !fmonitors.empty() || dumping() || !dumpPorts.empty() ||
      !objOverrides.empty() || !direct_.empty() || !c.before.empty() || c.queued || c.netLater || planRun.sweepQueued ||
      c.active != c.comps.size())
    return refuse();
  for (uint8_t q : planRun.queued)
    if (q) return refuse();
  for (uint32_t i = 0; planRun.unran && i < p.count; ++i)
    if (c.wakesBy[p.objs[i]]) return refuse();  // a write there does not say so (Kernel::mark)
  vd_fuse& f = *fuse_;
  // The threads: each at a point the function knows.
  auto taskOf = [&](const Thread& th) {  // the innermost branch that has its statement: they lie in their fork, and so
                                         // behind its task
    uint32_t t = th.code < fuseTask_.size() ? fuseTask_[th.code] - 1 : kNone32;
    for (uint32_t i = t; i < p.numTasks; ++i)
      if (p.tasks[7 * i] == p.tasks[7 * t] && th.pc >= p.tasks[7 * i + 5] && th.pc < p.tasks[7 * i + 6]) t = i;
    return t;
  };
  std::vector<uint32_t> threadOf(p.numTasks, kNone32);
  for (uint32_t t = 0; t < p.numTasks; ++t)
    f.tasks[t].pc = kNone32, f.tasks[t].waits = f.tasks[t].queued = f.tasks[t].join = 0, f.tasks[t].time = UINT64_MAX,
    f.tasks[t].seq = f.tasks[t].serial = 0;
  uint32_t waiting = 0;  // those that some event has to wake
  for (uint32_t i = 0; i < threads.size(); ++i) {
    const Thread& th = threads[i];
    if (th.state == ThreadState::Done) continue;
    const uint32_t t = taskOf(th);
    if (t == kNone32 || threadOf[t] != kNone32 || th.detached || !th.calls.empty() || !th.frames.empty() ||
        !th.temps.empty())
      return refuse();
    const uint32_t* point = nullptr;
    const bool cond = !th.waiters.empty() && waiters[th.waiters.back()].edge == 3;  // it stands at a `wait`
    for (uint32_t k = p.tasks[7 * t + 2]; k < p.tasks[7 * t + 3]; ++k)
      if (const uint32_t at = p.points[3 * k + 2];
          p.points[3 * k] == th.pc && th.waitingJoin == (at == vd_fuse::kJoin) &&
          (th.waiters.empty() || cond == (at != kNone32 && at & vd_fuse::kCond)))
        point = p.points + 3 * size_t(k);
    if (!point || th.loops.size() != point[1]) return refuse();
    threadOf[t] = i;
    f.tasks[t].pc = th.pc;
    std::copy(th.loops.begin(), th.loops.end(), f.tasks[t].loops);
    if (th.waitingJoin) f.tasks[t].join = th.joinCount;
    if (i == tid || th.waitingJoin) continue;
    if (th.waiters.empty()) {
      ++waiting;
      continue;
    }
    if (point[2] == kNone32) return refuse();
    f.tasks[t].waits = th.pc | (cond ? vd_fuse::kCond : 0);
    f.tasks[t].serial = waiters[th.waiters.back()].serial;
  }
  for (uint32_t t = 0; t < p.numTasks; ++t)  // (a branch whose fork another thread has: none such)
    if (const uint32_t i = threadOf[t], up = p.tasks[7 * t + 4];
        i != kNone32 && threads[i].parent != (up == kNone32 ? kNone32 : threadOf[up]))
      return refuse();
  // The queue: threads whose time comes, and nothing else.
  bool good = true;
  uint64_t seq = 0;
  f.head = f.tail = f.nbaTail = 0;
  f.active = f.rings[0], f.nba = f.rings[1];
  sched.forEachPending([&](uint64_t time, const Event& ev) {
    if (ev.kind != Event::Resume) return void(good = false);
    const Thread& th = threads[ev.a];
    if (th.gen != ev.gen || th.state == ThreadState::Done) return;  // nothing happens then
    const uint32_t t = taskOf(th);
    if (threadOf[t] != ev.a || f.tasks[t].waits || f.tasks[t].time != UINT64_MAX) return void(good = false);
    --waiting;
    f.tasks[t].seq = ++seq;
    if (time != now)
      f.tasks[t].time = time;
    else if (f.tail == vd_fuse::kTasks)
      good = false;
    else
      f.active[f.tail++].code = t;
  });
  if (!good || waiting) return refuse();  // (somebody waits for something else)
  for (uint32_t i = 0; i < p.count; ++i)
    for (const Watch& w : watchers[p.objs[i]])
      if (w.kind != Watch::Waiter) return refuse();
  for (uint32_t i = 0; i < c.comps.size();
       ++i) {  // nothing waits: what the processes and the logic read from outside is what vals has
    if (c.comps[i].unknown) lookForUnknown(i);
    if (c.comps[i].unknown && !program->components[i].flow) return refuse();
    if (!loadExternal(i, true, false) || !loadExternal(i, false, false)) return refuse();
  }
  if (c.blind || c.dim) return refuse();

  // In.
  for (uint32_t i : threadOf)
    if (i != kNone32) {
      for (uint32_t w : threads[i].waiters) {
        waiters[w].live = false;
        freeWaiters.push_back(w);
      }
      threads[i].waiters.clear();
      ++threads[i].gen;
    }
  sched.clear();
  for (uint32_t t = 0; t < p.numTasks; ++t)
    if (const uint32_t target = p.tasks[7 * t + 1]; target < vd_fuse::kMember)
      f.tasks[t].serial = planRun.serial[target];
  for (uint32_t g = 0; g < plan.groups.size() && g < 32; ++g) f.groupSerial[g] = planRun.serial[g];
  f.running = taskOf(threads[tid]);
  f.sweepQueued = f.cycleQueued = f.netLater = f.groupQueued = f.passed = 0;
  f.serial = waiterSerial, f.seq = seq;
  vd_loop& l = f.loop;
  l.state = c.state, l.uniforms = c.uniforms;
  l.now = now, l.until = UINT64_MAX;
  l.cycles = 0, l.steps = statements;
  l.pending = l.unsettled = l.netFirst = 0;
  l.seed = &hiddenSeed;
  p.run(&hot, &f);

  // Out: time, the variables' listeners, the queue, in the order the function has them.
  if (l.cycles >= 8) {
    fuseBackoff_ = 1;
  } else {
    fuseWait_ = fuseBackoff_;
    fuseBackoff_ = std::min(fuseBackoff_ * 2, 1024u);
  }
  now = l.now;
  if (sched.now() != now) sched.advance(now);
  statements = l.steps;
  stepBudget = eventBudget;
  c.single += l.cycles;
  c.stale = true, c.fresh = 0;
  ++c.epoch;
  for (uint32_t i = 0; i < p.count; ++i)
    if (const uint32_t o = p.objs[i]; plan.senses.begin(o) != plan.senses.end(o))
      planRun.last[o] = static_cast<uint8_t>(vals[staticSlot_[o]].bit(0));
  struct Wait {
    uint64_t serial;
    uint32_t task, group;
  };
  std::vector<Wait> waits;
  for (uint32_t g = 0; g < plan.groups.size() && g < 32; ++g) waits.push_back({f.groupSerial[g], kNone32, g});
  for (uint32_t t = 0; t < p.numTasks; ++t)
    if (f.tasks[t].waits || p.tasks[7 * t + 1] < vd_fuse::kMember) waits.push_back({f.tasks[t].serial, t, kNone32});
  std::stable_sort(waits.begin(), waits.end(), [](const Wait& x, const Wait& y) { return x.serial < y.serial; });
  for (uint32_t t = 0; t < p.numTasks; ++t)  // branches that are over, and new ones
    if (uint32_t& i = threadOf[t]; p.tasks[7 * t + 4] != kNone32 && (i == kNone32) != (f.tasks[t].pc == kNone32)) {
      const uint32_t code = processes[p.tasks[7 * t]].first;
      if (i == kNone32)
        i = spawnThread(code, f.tasks[t].pc, codes[code].ins[f.tasks[t].pc].scope), threads[i].tid = i,
        ++threads[i].gen;
      else
        threads[i].parent = kNone32, endThread(i), i = kNone32;
    }
  for (uint32_t t = 0; t < p.numTasks; ++t)
    if (const uint32_t i = threadOf[t]; i != kNone32) {
      Thread& th = threads[i];
      const Code& code = codes[th.code];
      const uint32_t up = p.tasks[7 * t + 4], first = p.tasks[7 * t + 5];
      th.pc = f.tasks[t].pc;
      th.state = ThreadState::Waiting;
      th.parent = up == kNone32 ? kNone32 : threadOf[up];
      if ((th.waitingJoin = f.tasks[t].join != 0)) th.joinCount = f.tasks[t].join, th.joinTarget = code.ins[th.pc].b;
      th.scopes.clear();  // the blocks it is in, by the text
      for (uint32_t at : fuseBlocks_[th.code])
        if (const Instr& in = code.ins[at]; at < th.pc && th.pc < in.b) {
          ScopeEntry& s = th.scopes.emplace_back();
          s.scope = in.a, s.exit = in.b, s.code = th.code, s.inherited = at < first;
          s.loopDepth = s.inherited ? 0 : loopsAround(code, at, first);
        }
      uint32_t depth = 0;
      for (uint32_t k = p.tasks[7 * t + 2]; k < p.tasks[7 * t + 3]; ++k)
        if (p.points[3 * k] == f.tasks[t].pc) depth = p.points[3 * k + 1];
      if (t == f.running) depth = f.tasks[t].queued, f.tasks[t].queued = 0;  // (it may be at any statement)
      threads[i].loops.assign(f.tasks[t].loops, f.tasks[t].loops + depth);
    }
  for (const Wait& w : waits) {
    if (w.task == kNone32 || p.tasks[7 * w.task + 1] != kNone32) {
      planRun.serial[w.task == kNone32 ? w.group : p.tasks[7 * w.task + 1]] = ++waiterSerial;
      continue;
    }
    for (uint32_t k = p.tasks[7 * w.task + 2]; k < p.tasks[7 * w.task + 3]; ++k)
      if (const uint32_t pc = f.tasks[w.task].waits, at = p.points[3 * k + 2]; pc & vd_fuse::kCond) {
        if (p.points[3 * k] == (pc & ~vd_fuse::kCond) && at != kNone32 && at & vd_fuse::kCond)
          registerCondWait(threadOf[w.task], at & ~vd_fuse::kCond);
      } else if (p.points[3 * k] == pc && at != kNone32 && at != vd_fuse::kJoin && !(at & vd_fuse::kCond)) {
        registerWait(threadOf[w.task], at);
      }
  }
  auto resume = [&](uint32_t t, uint64_t time, int region) {
    Event ev;
    if (const uint32_t target = p.tasks[7 * t + 1]; target != kNone32) {
      ev.kind = Event::RunExact;
      ev.a = target - static_cast<uint32_t>(plan.groups.size());
      planRun.queued[target] = 1;
    } else {
      ev.kind = Event::Resume;
      ev.a = threadOf[t];
      ev.gen = threads[threadOf[t]].gen;
    }
    schedule(time, std::move(ev), region);
  };
  auto put = [&](const vd_fuse::Item& i, int region) {
    if (i.code < 32) return resume(i.code, now, region);
    if (i.code == 34) {  // each of them has an event of its own here
      for (uint32_t n = 0; n < p.numLooks; ++n) mark(p.looks[n]);
      return;
    }
    Event ev;
    if (i.code == 32) {
      ev.kind = Event::Sweep;
    } else if (i.code == 33) {
      ev.kind = Event::Cycle;
      c.queued = true;
    } else if (i.code < 128) {
      ev.kind = Event::Nba;
      ev.a = p.nba[i.code - 64];
      ev.b = 0;
      ev.width = objects[ev.a].width;
      ev.value = LogicVec(ev.width);
      ev.value.a()[0] = i.a, ev.value.b()[0] = i.b;
    } else {
      ev.kind = Event::RunGroup;
      ev.a = i.code - 128;
      planRun.queued[ev.a] = 1;
    }
    schedule(now, std::move(ev), region);
  };
  settleLeads(false);  // (nobody is to be told: the function has done that)
  for (uint32_t i = f.head; i < f.tail; ++i) put(f.active[i], 0);
  for (uint32_t i = 0; i < f.nbaTail; ++i) put(f.nba[i], 2);
  std::vector<uint32_t> later;
  for (uint32_t t = 0; t < p.numTasks; ++t)
    if (f.tasks[t].time != UINT64_MAX) later.push_back(t);
  std::sort(later.begin(), later.end(), [&](uint32_t x, uint32_t y) { return f.tasks[x].seq < f.tasks[y].seq; });
  for (uint32_t t : later) resume(t, f.tasks[t].time, 0);
  c.netLater = f.netLater;
  for (uint32_t i = 0; i < c.comps.size(); ++i)
    if (const uint32_t fired = l.pending & program->components[i].groups)
      c.comps[i].fired = fired, c.comps[i].firedAt = now, c.comps[i].pending = true;
  for (uint32_t i = 0; i < p.inputs; ++i) {  // written since the logic settled
    if (!(l.unsettled >> i & 1)) continue;
    const uint32_t o = p.objs[i];
    if (!plan.goesBy(o)) continue;
    LogicVec was(objects[o].width);
    was.a()[0] = l.before[2 * i], was.b()[0] = l.before[2 * i + 1];
    c.before.push_back({o, 0, staticSlot_[o], std::move(was)});
  }
  planRun.sweepQueued = f.sweepQueued;
  if (plan.delays.on && (f.passed || l.pending)) {  // (digital_fuse_settled.cpp) what has been noted is to be done now
    leaveAll();
    if (f.passed && planRun.sweepQueued) sweepEvent();
  }
  if (f.running == kNone32) return kNone32;
  if (const uint32_t target = p.tasks[7 * f.running + 1]; target != kNone32) {  // what is left of its body
    planRun.queued[target >= vd_fuse::kMember ? target - vd_fuse::kMember : target] =
        1;  // its own writes do not wake it
    if (!c.queued && std::ranges::any_of(c.comps, &CycleRun::Component::pending))
      c.queued = c.due = true;  // (groupRuns: in the middle of a group, before the cycle has its place)
    runBody(processes[p.tasks[7 * f.running]].first, false, f.tasks[f.running].pc);
    if (target >= vd_fuse::kMember) {  // ... and the rest of its group
      const uint32_t group = target - vd_fuse::kMember;
      bool after = false;
      for (const Plan::Batch& b : plan.groups[group].batches)
        for (uint32_t m = b.first; m < b.first + b.count && !finished; ++m) {
          if (after && !b.alone) queueCycle();
          if (after && !cycleTook(m)) runBody(processes[plan.members[m]].first);
          after = after || plan.members[m] == p.tasks[7 * f.running];
        }
      queueCycle();
      planRun.queued[group] = 0;
      planRun.serial[group] = ++waiterSerial;
      return kNone32;
    }
    planRun.queued[target] = 0;
    planRun.serial[target] = ++waiterSerial;
    return kNone32;
  }
  return threadOf[f.running];
}

}  // namespace vams::dig
