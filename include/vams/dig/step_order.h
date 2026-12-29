// The order in which a time step's work is done where the logic, the groups of clocked processes and the kernels meet.
//
// The standard leaves the order of the active events open (IEEE 1364-2005 11.4.2). A design must all the same run in
// one order, whichever way it runs: on the event queue with its kernels (src/dig/planrun.cpp, cycle.cpp), as a loop
// with the kernels in it (src/backend/digital_code_loops.cpp, ExpressStep) or as a bench that is one function
// (src/backend/digital_fuse.h). So the order is written down here, once, and `M` carries it out: at once, or as code. A
// `Bool` of M is a bool, or an i1 of the program.
//
// The words: a *group* is the clocked processes that one edge list wakes; its kernels take what they read from outside
// when it runs, in the active region, and compute and write in the *cycle*, in the region of the `<=`. A clock of the
// design's *own* is a variable that a kernel writes, or a net that hangs on such.
#pragma once
#include <cstdint>

namespace vams::dig {

enum OwnClocks : uint32_t { kVariables = 1, kNets = 2 };

// The combinational logic settles. Where a cycle is still to come, its groups ran before the logic did: they go by the
// nets as they were (what they compute then is what they would have computed at once), and the kernels get the newer
// ones after it.
template <class M>
void logicSettles(M& m) {
  m.either(m.cycleIsToCome(), [&] { m.keepOlderNets(); }, [&] { m.takeNets(); });
  m.settle();
  m.fireOwnClocks(kNets);
}

// Group g was woken. What its processes write with `<=` is written in the order of the text where somebody waits for
// it: those come first (Plan::Batch::alone), and the cycle, which wakes others only through logic, takes its place
// behind them.
template <class M>
void groupRuns(M& m, uint32_t g) {
  if (m.clockIsMade(g)) m.settleIfAsked();  // it takes its edges from settled logic
  m.takeInputs(g);                          // the kernels: from now on they have a cycle to do
  if (!m.kernelsWakeSomebody()) m.queueCycle();
  m.eachMember(g, [&](uint32_t member, bool alone) {
    if (!alone) m.queueCycle();
    m.runMember(g, member);
  });
  m.queueCycle();
  m.waitAgain(g);
}

// The cycle: the kernels compute and write for all the groups that ran. Where nothing else is to be done in this time
// step they go on with the groups that their own clocks wake; else those are events like any others.
template <class M>
void cycleRuns(M& m) {
  const typename M::Bool alone = m.nothingElse();
  m.runKernels(alone);
  m.tellWaiters();
  m.when(m.keptOlderNets(),
         [&] { m.takeSettledNets(); });  // (what a `<=` before it wrote is for the next time that the logic settles)
  m.when(m.no(alone), [&] {
    m.fireOwnClocks(kVariables);
    m.queueLogicForNets();
  });
}

// The groups with which group `g` must not share a cycle, a bit each (Plan::bitOf), if they ran before it. `ordered`
// (vd_component::ordered): they write one memory, and the kernel does their writes in the order of their numbers;
// `apart` (Plan::apart): one writes with `=` what the other reads.
constexpr uint32_t clashes(uint32_t g, uint32_t ordered, uint32_t apart) {
  const uint32_t bit = 1u << g, later = ~((bit << 1) - 1);
  return (ordered & bit ? ordered & later : 0) | (apart & bit ? apart & ~bit : 0);
}

}  // namespace vams::dig
