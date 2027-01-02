// The static schedule of a bound design (src/dig/plan.cpp): which processes, continuous
// assignments and gates the kernel can run without a thread, a waiter or an event each.
//
// The event queue of clause 11 leaves the order of the events of one region open (11.4.1,
// 11.4.2). The plan uses that freedom, nothing else:
//
//   * a *group* is every clocked process one edge list wakes (`always @(posedge clk) ...`
//     whose body cannot suspend and writes only by non-blocking assignment, or variables no
//     other process reads): one change, one event, one loop over the group's instances;
//     their non-blocking writes are one event of the Nba region;
//   * the *sweep* is the combinational logic (continuous assignments, and
//     `always @*` blocks that are functions of what they read): units in dependency order
//     with a dirty bit each. A change marks the units that read the changed bits; one event
//     evaluates the marked units in that order, each at most once unless there is a loop
//     (units that lead to a variable somebody waits for: an event each, Plan::queuedUnits;
//     not when groups alone wait: they take the edges of the settled logic, and a group whose
//     clock the plan itself makes runs after the sweep that is pending then);
//   * an *exact* process is any other `always @(...)` whose body cannot suspend: an event of
//     its own, in the order the thread would have had, but no thread and no waiter.
//
// Everything else stays as it was (threads, waiters, one event per evaluation). A process
// is in a group or in the sweep only if nobody can tell the difference: a variable whose
// every change somebody waits for (`observed`) is never written twice in a row there.
//
// `vera --run` and a compiled program use the same plan (the program reads it from its
// image), so both run a design in the same order; a program has kernels for groups and their
// logic (src/backend/digital_cycle.cpp), run by src/dig/cycle.cpp in the same order.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

#include "vams/base/config.h"

namespace vams::dig {

// Compressed rows: the entries of row i are list[start[i] .. start[i + 1]).
template <class T>
struct Rows {
  std::vector<uint32_t> start;
  std::vector<T> list;
  const T* begin(uint32_t i) const { return i + 1 < start.size() ? list.data() + start[i] : nullptr; }
  const T* end(uint32_t i) const { return i + 1 < start.size() ? list.data() + start[i + 1] : nullptr; }
};

struct Plan {
  bool on = false;              // false: every table is empty and the kernel runs threads and events only
  uint32_t made = 0xFFFFFFFFu;  // processes from this one on are the plan's own (src/dig/rewrite.h): logic that is
                                // evaluated at time 0, as an assignment is
  bool shows = false;   // some process has an SOp::Show: what a dump shows of routines is right only if no kernel runs
                        // from its $dumpvars on
  bool late = false;    // some logic of the sweep is written with `<=` in the text: groups that are woken go before a
                        // sweep (Planner::staysLate)
  bool shorts = false;  // the function of some assignment reads variables that are none of its arguments: it is not
                        // looked at while the processes begin
  uint32_t madeObjects = 0xFFFFFFFFu;  // ... and variables: in a clocked process nothing of them is left when it ends
  uint32_t cells = 0, cellsEnd = 0;    // those of [cells, cellsEnd) came of user-defined primitives (udp_plan.cpp)
  // A primitive gives its output at once, and the logic behind it has settled before the first `<=` is made. It is a process that writes
  // with `<=` itself here: whoever is woken in the same moment has to find that logic settled (Kernel::settleCells).
  bool ofCell(uint32_t o) const { return o - cells < cellsEnd - cells; }

  // ---- the sweep ----
  // Unit = a continuous assignment, or an `always` block that computes combinational values.
  // Its number is its place in the order of evaluation.
  struct Unit {
    uint32_t id = kNone32;  // assigns[id] or processes[id]; kNone32: padding
    bool proc = false;
  };
  std::vector<Unit> units;
  // Units below `queuedUnits` lead to a variable somebody waits for, who could tell in how many
  // steps it settled: each has an event of its own when marked, as in the event queue. The
  // rest is evaluated to the end in one event.
  uint32_t queuedUnits = 0;  // a multiple of 64
  // Units [first, first + count) are instances of one shape (Canon): one function's work.
  struct Batch {
    uint32_t first = 0, count = 0;
    bool constant = false;  // reads nothing: evaluated once, at time 0
    bool alone = false;     // a process whose writes wake somebody: run by itself, before the others of its group
  };
  std::vector<Batch> batches;
  // Who reads: a change of (object, element) marks unit `unit` when it touches `mask`.
  struct Fan {
    uint32_t unit = 0;
    uint64_t mask = 0;
  };
  Rows<Fan> objFan;  // per object: units that read any element of it
  std::vector<uint32_t>
      cellBase;       // per object: its row 0 in cellFan, or kNone32 (no unit reads a fixed element of an array)
  Rows<Fan> cellFan;  // per element of those objects

  // ---- groups and exact processes ----
  struct Group {
    std::vector<Batch> batches;  // of `members`
    uint64_t delay = 0;          // ticks: `q <= #1 d`, of all that they write
    bool derived = false;  // the plan's own processes or logic make a clock of it: it runs when the logic has settled
  };
  std::vector<Group> groups;
  // How long after an edge something is still written: the longest of these delays. `own`: kernels follow clocks that
  // the design makes itself; what one of them wakes writes later again, and only if all have one delay is the order of
  // all that the kernel's.
  uint64_t reach(bool own) const {
    if (delays.on) return delays.reach;
    uint64_t least = ~uint64_t(0), most = 0, made = 0;
    for (const Group& g : groups) least = std::min(least, g.delay), most = std::max(most, g.delay), made += g.derived;
    return !own || !most ? most : least == most ? most * (1 + made) : ~uint64_t(0);
  }
  std::vector<uint32_t> members;  // processes, by group and batch
  std::vector<uint32_t> exact;    // processes
  // Who wakes: a change of an object fires `target` (a group, or groups.size() + an index of `exact`).
  struct Sense {
    uint32_t target = 0;
    uint8_t edge = 0;  // 0 any change, 1 posedge, 2 negedge
  };
  Rows<Sense> senses;  // per object

  // A loop of a thread that does nothing but drive one variable, which only groups wait for:
  // `repeat (n) begin #5 clk = 1; #5 clk = 0; end`, `forever #5 clk = ~clk`.
  struct Clock {
    struct Step {
      uint32_t delay = 0;  // expression
      uint8_t value = 0;   // 0, 1; 2: the opposite of what it is
    };
    uint32_t code = 0, head = 0, obj = 0, scope = 0;
    bool counted = false;     // `repeat`: the head tests Thread::loops
    std::vector<Step> steps;  // wait, then assign
  };
  std::vector<Clock> clocks;

  // Units of the sweep with a delay (`assign #1`, module paths), which the kernels take as logic without one
  // (src/dig/plan_delays.cpp, settled.cpp).
  struct Delays {
    enum Root : uint8_t {
      kClock = 1,      // it wakes clocked processes: no two of these may change at one time
      kOverLogic = 2,  // ... some of them over logic, after a delay perhaps
      kEarly = 4,      // what hangs on it may change before all processes that are woken with it have read that
    };
    bool on = false;
    uint64_t reach = 0;         // everything that a change starts, timing checks too, is over after so long
    uint64_t looks = 0;         // ... and whatever the bench looks at has its value: no clock may move before the other
    uint64_t quiet = 0;         // so long after the last change nothing remembers when it was
    std::vector<uint8_t> root;  // per variable from outside: the above
  } delays;

  std::vector<uint32_t> placeOf;  // per process: its index in `members`, `units` or `exact` ...
  enum class Mode : uint8_t {
    Thread,
    Group,
    Sweep,
    Exact,
    Never /* nothing it waits for ever changes: it does not run, and what it would write stays as it is */,
    Joined /* its statements stand in another process (Planner::join) */
  };
  static bool runs(Mode m) { return m != Mode::Never && m != Mode::Joined; }
  std::vector<Mode> mode;      // ... by this
  std::vector<uint8_t> swept;  // per continuous assignment: a unit of the sweep
  std::vector<uint8_t>
      observed;  // per object: the kernel must hear of every change (Kernel::changedAt); 2: groups alone wait for it;
                 // 3: nobody but a module path or a timing check (Plan::delays)
  // What logic keeps from its last run: whether its value is a function of what it reads now. Who wants to evaluate a
  // unit for another reason than that something it waits for has changed asks Kernel::whenWanted (at run time) or
  // Design::keep (the kernels).
  enum class Keep : uint8_t {
    Nothing,   // a function: it may be evaluated at any time, as often as anybody likes
    Selector,  // it keeps its value only while a selector has unknown bits, and hangs on variables of clocked processes
               // alone
    Latch,     // it keeps its value on some path: it is evaluated with that value in place, in the order of the sweep
    Listed,  // its event control does not name all that it reads: its value is that of its last run until what it names
             // changes
  };
  std::vector<Keep> keepOf;  // per process of the sweep; evaluated by events: Listed or Nothing
  Keep keep(uint32_t u) const {
    return units[u].proc && units[u].id < keepOf.size() ? keepOf[units[u].id] : Keep::Nothing;
  }
  std::vector<uint8_t> loops;    // while compiling, per unit: it is in a loop of the logic (through latches, mostly)
  std::vector<uint8_t> unnamed;  // per object: Listed logic reads it, and does not name it: a change runs nothing, but
                                 // the kernels have to have it
  // Per object: Listed logic of the sweep names it. A second change of one before the logic settles may bring the old
  // value back: that wakes such logic, and a kernel, which compares, would not see it. (Empty: there is none.)
  std::vector<uint8_t> naming;
  bool names(uint32_t o) const { return o < naming.size() && naming[o]; }
  // A change of the variable is one for the logic, or for what the kernels know of it.
  bool toLogic(uint32_t o) const { return objFan.begin(o) != objFan.end(o) || (o < unnamed.size() && unnamed[o]); }
  std::vector<std::pair<uint32_t, uint64_t>>
      unseen;  // variables, or bits of them, that nobody can see (Planner::dropDead): 0 from the start
  // What the logic goes by until it settles again is the value before the last change (Kernel::keepForLogic); of a clock
  // of a design with delays it is asked, too.
  bool goesBy(uint32_t o) const {
    return objFan.begin(o) != objFan.end(o) || cellBase[o] != kNone32 || (delays.on && delays.root[o]);
  }
  uint32_t apart = 0;  // groups (bitOf) of which one writes with `=` what another reads: right in the kernels only if
                       // they come at different times
  std::vector<uint8_t> threadReads;  // per object: a thread, a task or a function may read it
  std::vector<uint8_t> midReads;     // ... or write it, after a clocked process has run, in the same time step (not one
                                     // that waits for nothing but time)
  std::vector<uint8_t> dumped;       // ... a value change dump may show it (empty: there is none)
  // The group's bit in the masks of the component kernels. With more than 32 groups the last bit stands for all from
  // the 32nd on: those that only clocks of the design's own wake (Planner::groups); which of them, says the state
  // (vd_component::wokenAt).
  bool wide() const { return groups.size() > 32; }
  uint32_t bitOf(uint32_t group) const { return group < 31 || !wide() ? group : 31; }
  // A variable that the plan has made (rewrite.h) and nobody waits for: written without a word to anyone.
  bool quiet(uint32_t o) const {
    return on && madeObjects && o >= madeObjects && !(o < observed.size() && observed[o]) &&
           objFan.begin(o) == objFan.end(o) && senses.begin(o) == senses.end(o) &&
           !(o < cellBase.size() && cellBase[o] != kNone32);
  }
};

struct Kernel;
struct Code;
struct Instr;
// A system task that only prints, or ends the run ($display, $strobe, $fwrite, $finish, ...): it may stand in a clocked
// process of a group. A kernel (src/backend) tells when a process comes to one; Kernel::sayOnly then runs the
// statements on the way there.
bool prints(const Instr& in);
bool dumps(const Instr& in);  // $dumpvars and its kin (18)
// The body with its loops of constant length written out: its jumps go forward, but for the end of a loop whose length
// the text does not give, or which would be too long (`backJump`): that one goes to the loop's test. False: a loop of
// another form
// (`repeat` with a count that varies). A body without loops is copied. (unroll.cpp)
// `edit`: with the values of the loop variables in place of them (src/dig/rewrite.h).
struct Rewriter;
bool unrollLoops(const Kernel& k, const Code& c, Code& out, Rewriter* edit = nullptr);
bool backJump(const Code& flat, uint32_t pc);

// The selector of a `case` before it was widened to its items (`case (a) 0: ...`).
uint32_t selector(const Kernel& k, uint32_t expr);

}  // namespace vams::dig
