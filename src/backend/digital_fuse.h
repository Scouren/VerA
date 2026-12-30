// The threads of a bench with the kernels in them, as one function (vd_fusion): for benches with
// several processes, where Gen::Express (digital_code.h) has one loop of one thread.
//
// What waits between two statements is what the event queue holds in Kernel::run, in the same order:
// a ring for the active region, one for the non-blocking region, a time per thread that waits for
// one, and per thread that waits for an event the statement it waits at. Who waits for a change is
// known here, so a write puts them in the ring directly, in the order in which they began to wait
// (Kernel::notify). The variables the threads write are values of this function.
//
// Whatever it cannot do (a system task but $display and its kin, an x on a clock or an input, an event of somebody else) it
// leaves to the kernel: what waits goes back to the queue (Kernel::fuse, src/dig/fuse.cpp), and the
// thread goes on in its ordinary body.
#pragma once
#include <array>
#include <map>
#include <set>
#include <vector>

#include "digital_code.h"

namespace vams::be::digital {

struct Fuse {
  Gen& g;
  Unit& x;
  const dig::Kernel& img;
  Gen::Express e;
  using SOp = dig::SOp;
  static constexpr uint32_t kMember = dig::vd_fuse::kMember, kTasks = dig::vd_fuse::kTasks,
                            kLoops = dig::vd_fuse::kLoops, kRing = dig::vd_fuse::kRing;
  enum Code : uint32_t {
    kSweep = 32,
    kCycle = 33,
    kLook = 34,
    kNba = 64,
    kGroup = 128
  };  // of a ring's entries; below 32: a task

  struct Task {
    uint32_t process = 0, code = 0;
    // A process without a thread: of Plan::exact, its Sense target; of a group, but in no component:
    // kMember + the group, whose turn runs it.
    uint32_t target = kNone32;
    LLVMBasicBlockRef after = nullptr;  // (a member) when it is done
    uint32_t parent = kNone32;          // the branch of a `fork` in that task, statements [first, last)
    uint32_t first = 0, last = kNone32;
    std::vector<uint32_t> forks;  // its own
    std::vector<int> depth;       // per statement: the `repeat` loops around it; -1: not reached
    int most = 0;
    std::vector<uint32_t> points;  // the statements it can go on at; + kCond: a `wait` that it stands at
    std::vector<LLVMBasicBlockRef> bb, out;
    LLVMBasicBlockRef start = nullptr;
    LLVMValueRef pc = nullptr, waits = nullptr, time = nullptr, seq = nullptr, serial = nullptr, queued = nullptr,
                 join = nullptr,
                 clear = nullptr;  // allocas; clear: so long after `time` it moves no clock (untilClock)
    std::vector<LLVMValueRef> loops;
    bool delays = false;
  };
  std::vector<Task> tasks;
  static constexpr uint32_t kCond = dig::vd_fuse::kCond;
  // Nets of the design that somebody waits for: each hangs on one register of a component. Their values are those of
  // the kernel's cells; an item of the ring, where the kernel would have an event for each, looks at them after a cycle
  // that changed such a register.
  struct Look {
    uint32_t obj, unit;
  };
  std::vector<Look> looks;
  LLVMValueRef f = nullptr;                                                                      // vd_fuse
  LLVMValueRef act = nullptr, nba = nullptr, head = nullptr, tail = nullptr, nbaTail = nullptr;  // allocas
  LLVMValueRef sweepQueued = nullptr, cycleQueued = nullptr, netLater = nullptr, runDirty = nullptr,
               groupQueued = nullptr;
  LLVMValueRef serial = nullptr, seq = nullptr, running = nullptr;
  std::map<uint32_t, LLVMValueRef> groupSerial;  // of the groups the variables wake
  LLVMBasicBlockRef next = nullptr, save = nullptr,
                    item = nullptr;  // item: leaves with the entry that was taken still to do
  uint32_t groupsUsed = 0;           // groups that can be in the ring

  Fuse(Gen& gen) : g(gen), x(gen.x), img(gen.img) {}

  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef get(LLVMTypeRef t, LLVMValueRef p) { return g.get(t, p); }
  void set(LLVMValueRef p, LLVMValueRef v) { g.set(p, v); }
  LLVMValueRef i32(uint32_t v) { return x.ci32(v); }
  LLVMValueRef c64(uint64_t v) { return x.ci64(v); }
  LLVMValueRef nz(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntNE, v, LLVMConstNull(LLVMTypeOf(v)), ""); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p) { return LLVMBuildNot(B(), p, ""); }
  LLVMValueRef sel(LLVMValueRef c, LLVMValueRef t, LLVMValueRef o) { return LLVMBuildSelect(B(), c, t, o, ""); }
  LLVMValueRef add(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAdd(B(), p, q, ""); }
  LLVMValueRef eq(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildICmp(B(), LLVMIntEQ, p, q, ""); }
  LLVMBasicBlockRef block(const char* n) { return g.block(n); }
  void to(LLVMBasicBlockRef b) { LLVMPositionBuilderAtEnd(B(), b); }
  void br(LLVMBasicBlockRef b) { LLVMBuildBr(B(), b); }
  template <class Fn>
  void when(LLVMValueRef c, Fn&& then) {
    LLVMBasicBlockRef yes = block("when"), after = block("after");
    LLVMBuildCondBr(B(), c, yes, after);
    to(yes);
    then();
    br(after);
    to(after);
  }
  void unless(LLVMValueRef good, LLVMBasicBlockRef leave);  // goes on where `good`

  // ---- what there is ----
  bool isTaskVar(uint32_t o) const { return g.canWrite(o); }
  uint32_t widthOf(uint32_t o) const {
    return img.objects[o].kind == elab::ObjKind::Event ? 32 : img.objects[o].width;
  }  // (an event counts how often it was triggered)
  bool controlled(uint32_t control) const;  // an event control on variables that only the tasks write
  bool lookedAt(uint32_t o) const;
  std::vector<uint32_t> readsOf(uint32_t expr) const;
  bool condition(uint32_t expr);  // of a `wait`: over such variables and nets
  bool findLooks();               // false: something else waits for what the components compute
  bool can(const Task& t, uint32_t pc);
  // The places of an assignment to parts of variables, or to several, from the left; none: it has one that is not
  // written here.
  std::vector<dig::LVal> leaves(uint32_t lval);
  bool isParts(const dig::Instr& in);
  // ... and the assignment; what it does not do here (an index that is x or outside) it leaves before anything has
  // changed.
  void assignParts(const std::vector<dig::LVal>& to, Val v, LLVMBasicBlockRef leave);
  // An element of a memory that only these processes know: written where it is.
  bool stores(const dig::LVal& l);
  std::set<uint32_t> named;  // what assignments and the processes that are not in this function read
  const std::set<uint32_t>& shared();
  void places(uint32_t lval, std::vector<uint32_t>& objs) const;
  std::vector<uint32_t> nbaVars;
  uint32_t nbaIndex(uint32_t o);
  // The depth of the loops at each statement; false: two ways reach one with different depths.
  bool walk(Task& t);
  // A thread and the branches of its forks, each a task: behind the one it is a branch of.
  bool addThread(Task t);
  // Where a block that is disabled stands: statements (enter, exit) of a task's text, and the branches of forks in it.
  struct Block {
    uint32_t task, enter, exit;
    std::vector<uint32_t> branches;
  };
  std::vector<Block> blocksOf(uint32_t scope) const;  // none: it is not all in these tasks
  bool plan();
  uint32_t ownGroups() const;    // what the design's own clocks can wake: processes in no kernel, too
  bool netClocks = false;        // some clocks of the design's own are nets
  std::set<uint32_t> runInputs;  // what the clocked processes read themselves

  // ---- the rings ----
  LLVMValueRef entryAt(LLVMValueRef ring, LLVMValueRef n);
  void push(LLVMValueRef code);
  void pushNba(uint32_t code, Val v);
  void fireGroup(uint32_t group);
  void fireGroups(LLVMValueRef woken, uint32_t which);  // in the order of their numbers

  // ---- a write ----
  // Who waits for variable `o`: the plan's targets in their order, and the tasks at an event control.
  struct Listener {
    LLVMValueRef when = nullptr;   // it is woken
    LLVMValueRef there = nullptr;  // (task) it waits for something of `o`
    LLVMValueRef serial = nullptr;
    uint32_t target = kNone32, task = kNone32;
  };
  bool sensed(uint32_t o) const;
  std::vector<Listener> listeners(uint32_t o, LLVMValueRef any, LLVMValueRef up, LLVMValueRef down);
  void wake(const Listener& l);
  // Those that wake, in the order in which they began to wait: a task by its number; a target of the
  // plan before the first task that began after it, else last (Kernel::notify's fireBefore).
  void wakeAll(std::vector<Listener>& all);
  // `leave`: where to go when the kernel has to do it; nothing has changed then.
  void write(uint32_t o, Val v, uint32_t vw, LLVMBasicBlockRef leave);

  // ---- the kernels ----
  LLVMValueRef comp(const CycleComponent& c, LLVMValueRef fn, std::vector<LLVMValueRef> more);
  LLVMValueRef edges(const CycleComponent& c, uint32_t which);
  void known(LLVMBasicBlockRef leave);  // no input has an x or z bit
  void inputs(bool net, bool settled);  // into the uniforms: as they are, or as the logic has seen them last
  // ---- the steps of step_order.h, as code. What cannot be done here goes back to the kernel with the entry of the
  // ring (`item`). ----
  using Bool = LLVMValueRef;
  template <class Then, class Else>
  void either(Bool c, Then&& then, Else&& other) {
    LLVMBasicBlockRef yes = block("yes"), no = block("no"), after = block("after");
    LLVMBuildCondBr(B(), c, yes, no);
    to(yes);
    then();
    br(after);
    to(no);
    other();
    br(after);
    to(after);
  }
  Bool no(Bool c) { return Not(c); }
  Bool cycleIsToCome() { return nz(get(x.i32, cycleQueued)); }
  void keepOlderNets();
  void takeNets() { inputs(true, false); }
  void settle();
  void fireOwnClocks(dig::OwnClocks which);
  // The event of the logic: it goes by the inputs as they are now.
  void sweep();
  struct Moved {
    Val was, is;
    LLVMValueRef changed;
  };
  Moved moved(const Look& l);
  void look();
  void settleIfAsked();  // a thread finds the logic settled, too (Kernel::execute)
  bool clockIsMade(uint32_t k) const { return img.plan.groups[k].derived; }
  bool kernelsWakeSomebody() const { return !looks.empty(); }
  bool cycleAsked = false;  // while the code of one group is made: it has asked for the cycle
  void takeInputs(uint32_t k);
  void queueCycle();
  template <class Fn>
  void eachMember(uint32_t k, Fn&& fn) {  // those that no component has, one after the other
    for (uint32_t t = 0; t < tasks.size(); ++t) {
      if (tasks[t].target != kMember + k) continue;
      const uint32_t place = img.plan.placeOf[tasks[t].process];
      fn(t, std::ranges::any_of(img.plan.groups[k].batches, [&](const dig::Plan::Batch& b) {
           return b.alone && place >= b.first && place < b.first + b.count;
         }));
    }
  }
  void runMember(uint32_t, uint32_t t);
  void waitAgain(uint32_t k);
  LLVMValueRef bump(LLVMValueRef counter, uint32_t by);
  Bool nothingElse();
  void runKernels(Bool alone);
  void tellWaiters();
  Bool keptOlderNets() { return e.inputs ? nz(get(x.i32, netLater)) : LLVMConstNull(x.i1); }
  void takeSettledNets() { set(netLater, i32(0)), inputs(true, true); }
  void queueLogicForNets();

  // ---- a design with delays (digital_fuse_settled.cpp) ----
  bool delayed() const { return img.plan.delays.on; }
  LLVMValueRef passed = nullptr;  // the logic has settled at this time, as far as it has no delay: who looks at it now
                                  // is not to see the kernels' state
  LLVMBasicBlockRef quit = nullptr;  // leaves with nothing in work
  bool looksAfterUpdates();
  int clocksByEvent =
      -1;  // what waits for an event, not for a time, may move a clock too soon after it (-1: not asked)
  uint64_t stillAfter(const Task& t, uint32_t pc);
  void logicPasses();
  void groupIsWoken(uint32_t k);
  void beforeUpdates();
  void settleBefore(LLVMValueRef first);

  // ---- the function ----
  LLVMValueRef at(size_t off) { return g.at(f, off); }
  LLVMValueRef taskAt(uint32_t t, size_t off);
  // Each value between vd_fuse and its variable here.
  template <class Fn>
  void eachPlace(Fn&& fn) {
    using F = dig::vd_fuse;
    using L = dig::vd_loop;
    const size_t l = offsetof(F, loop);
    fn(x.i64, e.now, at(l + offsetof(L, now))), fn(x.i64, e.count, at(l + offsetof(L, cycles))),
        fn(x.i64, e.steps, at(l + offsetof(L, steps)));
    fn(x.i32, e.pending, at(l + offsetof(L, pending))), fn(x.i32, e.unsettled, at(l + offsetof(L, unsettled)));
    fn(x.i32, sweepQueued, at(offsetof(F, sweepQueued))), fn(x.i32, cycleQueued, at(offsetof(F, cycleQueued))),
        fn(x.i32, netLater, at(offsetof(F, netLater))), fn(x.i32, passed, at(offsetof(F, passed)));
    fn(x.i32, groupQueued, at(offsetof(F, groupQueued))), fn(x.i64, serial, at(offsetof(F, serial))),
        fn(x.i64, seq, at(offsetof(F, seq)));
    fn(x.i32, running, at(offsetof(F, running)));
    fn(x.ptr, act, at(offsetof(F, active))), fn(x.ptr, nba, at(offsetof(F, nba)));
    fn(x.i32, head, at(offsetof(F, head))), fn(x.i32, tail, at(offsetof(F, tail))),
        fn(x.i32, nbaTail, at(offsetof(F, nbaTail)));
    for (auto& [k, p] : groupSerial) fn(x.i64, p, at(offsetof(F, groupSerial) + 8 * size_t(k)));
    for (uint32_t t = 0; t < tasks.size(); ++t) {
      using T = F::Task;
      Task& k = tasks[t];
      fn(x.i32, k.pc, taskAt(t, offsetof(T, pc))), fn(x.i32, k.waits, taskAt(t, offsetof(T, waits))),
          fn(x.i32, k.queued, taskAt(t, offsetof(T, queued)));
      if (k.join) fn(x.i32, k.join, taskAt(t, offsetof(T, join)));
      fn(x.i64, k.time, taskAt(t, offsetof(T, time))), fn(x.i64, k.seq, taskAt(t, offsetof(T, seq))),
          fn(x.i64, k.serial, taskAt(t, offsetof(T, serial)));
      for (size_t i = 0; i < k.loops.size(); ++i) fn(x.i64, k.loops[i], taskAt(t, offsetof(T, loops) + 8 * i));
    }
  }
  LLVMBasicBlockRef leaveAt(Task& t, uint32_t pc);
  LLVMBasicBlockRef target(Task& t, uint32_t pc);

  LLVMValueRef make();
  static constexpr uint64_t kMostSteps = 100000;  // of one time step
  // Nothing is left at this time: on to the next at which a task goes on.
  void advance();
  void body(Task& t);
  void stop(Task& t);  // whatever it waits for
  // A branch is over: the last one lets the thread with the `fork` go on (Kernel::endThread).
  void endBranch(Task& t);
  // Kernel::disableScope: the branches of the block's forks are over, the thread in it goes on behind it. Left to the
  // body if one of them is about to run, or several threads are in the block.
  void disable(Task& t, uint32_t pc, LLVMBasicBlockRef leave);
  // vd_fusion.
  LLVMValueRef table(LLVMValueRef fn);
};

}  // namespace vams::be::digital
