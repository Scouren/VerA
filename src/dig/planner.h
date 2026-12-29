// The planner: Kernel::buildPlan's work (src/dig/plan.cpp says what the plan may do and why), a private header of the
// files plan*.cpp.
//
// In the order of the work (`build`, plan.cpp):
//   1. rewrite the text          plan_rewrite.cpp   calls, loops, split vectors, nets for edges, primitives, what
//   nobody sees
//   2. gates and shared nets     plan_nets.cpp      become assignments
//   3. what is read and written  plan_reads.cpp     a Body for each process, bit by bit
//   4. the modes                 plan_modes.cpp     group, sweep, exact, thread: until nothing changes any more
//                                plan.cpp           who may share a variable with whom
//   5. the order                 plan_order.cpp     units of the sweep, groups, who marks and who wakes whom
#pragma once
#include <algorithm>
#include <bit>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "vams/dig/canon.h"
#include "vams/dig/kernel.h"
#include "vams/dig/operands.h"
#include "vams/dig/rewrite.h"

namespace vams::dig::planning {

constexpr uint32_t kAny = kNone32;  // any element of an array

constexpr uint32_t kWidest = 4096;  // bits of a value the plan takes

struct Bits {  // bits of one element (or of any: kAny) of an object
  uint32_t obj, elem;
  uint64_t mask;           // of an object of more than 64 bits: a bit for every `grain` of them
  uint32_t lo = 0, w = 0;  // ... which are exactly [lo, lo + w); w 0: not known, those of the mask
};
// A list for each of many rows, most of one or two entries: linked, in one table.
template <class T>
class Lists {
 public:
  explicit Lists(size_t rows) : ends_(rows, {kNone32, kNone32}) {}
  void add(uint32_t row, T v) {
    const uint32_t at = static_cast<uint32_t>(all_.size());
    all_.push_back({std::move(v), kNone32});
    auto& [first, last] = ends_[row];
    (first == kNone32 ? first : all_[last].next) = at, last = at;
  }
  const T* last(uint32_t row) const { return ends_[row].second == kNone32 ? nullptr : &all_[ends_[row].second].v; }
  struct Entry {
    T v;
    uint32_t next;
  };
  struct It {
    using difference_type = std::ptrdiff_t;
    using value_type = T;
    const Entry* all = nullptr;
    uint32_t at = kNone32;
    const T& operator*() const { return all[at].v; }
    It& operator++() { return at = all[at].next, *this; }
    It operator++(int) {
      const It was = *this;
      return ++*this, was;
    }
    bool operator==(const It& o) const { return at == o.at; }
  };
  struct Row {
    It from;
    It begin() const { return from; }
    It end() const { return {from.all, kNone32}; }
  };
  Row operator[](uint32_t row) const { return {{all_.data(), ends_[row].first}}; }

 private:
  std::vector<Entry> all_;
  std::vector<std::pair<uint32_t, uint32_t>> ends_;
};
inline uint64_t maskOf(uint32_t w) {
  return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1;
}
inline uint64_t grain(uint32_t width) {
  return (uint64_t(width) + 63) / 64;
}
// The mask bits that [lo, lo + w) of a vector touches.
inline uint64_t touches(uint32_t width, uint64_t lo, uint32_t w) {
  const uint64_t g = grain(width), from = lo / g, to = (lo + w - 1) / g;
  return maskOf(static_cast<uint32_t>(to - from + 1)) << from;
}
inline uint64_t whole(uint32_t width) {
  return touches(width, 0, width);
}
inline bool overlap(const Bits& x, const Bits& y) {
  return x.obj == y.obj && (x.elem == y.elem || x.elem == kAny || y.elem == kAny) &&
         (x.w && y.w ? x.lo < y.lo + y.w && y.lo < x.lo + x.w : (x.mask & y.mask) != 0);
}

struct Write {
  Bits to;
  uint32_t pc;
  bool nba;
  bool exactBits;  // a constant place: these bits are written, not some of them
};
struct Body {
  std::vector<Write> writes;
  std::vector<std::pair<uint32_t, Bits>> reads;  // (pc, what)
  bool says = false;                             // it has a system task (`prints`)
  uint64_t delay = 0;                            // of every `<=` that it has (`q <= #1 d`)
};

struct Planner {
  using Senses = std::vector<std::vector<std::pair<uint32_t, uint8_t>>>;
  Kernel& k;
  Plan& p;
  std::vector<int8_t> known;  // per expression: fusable (1), not (0), not asked (-1)

  explicit Planner(Kernel& kernel) : k(kernel), p(kernel.plan), known(kernel.exprs.size(), -1) {}

  // ---- expressions: values of static vectors, no calls ----
  bool cell(uint32_t o) const;
  bool fusable(uint32_t id);
  bool index(uint32_t id) { return fusable(id) && (k.exprs[id].isSigned() || k.exprs[id].width < 64); }
  bool decide(uint32_t id);
  // The value of an index that reads nothing. `constant`: it reads nothing.
  bool constIndex(uint32_t id, elab::I128& v, bool& constant);
  bool constElem(uint32_t o, uint32_t indexList, uint32_t& elem, bool& constant);  // false: no such element
  // The bits of storage `id` reads, when only `mask` of its value matters (exactly [lo, lo + w), if w is given).
  void reads(uint32_t id, uint64_t mask, std::vector<Bits>& out, uint32_t lo1 = 0, uint32_t w1 = 0);

  // ---- bodies ----
  bool target(uint32_t lval, uint32_t pc, bool nba, Body& b);
  // The ticks that a `<=` waits, if they are a constant.
  bool delayed(const Instr& in, uint64_t& d) const;
  // The body of `always @(...) body` (unrolled): instructions 1 .. n - 2, forward jumps, values the plan can hold.
  bool body(const Code& c, Body& b);
  // The arguments of a system task: anything that changes nothing in the design (Kernel::sayOnly evaluates them).
  bool readsOf(const Instr& in, uint32_t pc, Body& b);
  template <class Fn>
  void successors(const Code& c, uint32_t pc, Fn&& to) {
    const Instr& in = c.ins[pc];
    switch (in.op) {
      case SOp::Jump: to(in.a); break;
      case SOp::JumpIfNot: to(pc + 1), to(in.a); break;
      case SOp::Case:
        for (uint32_t i = 0; i < c.caseTables[in.b][0]; i += 2) to(c.caseTables[in.b][2 + i]);
        to(in.c);
        break;
      default: to(pc + 1);
    }
  }
  // No path writes an observed variable twice, and every path writes the observed ones in
  // one order (that of their first statement): what `@(r)` sees is then the same whether the
  // writes are applied as they come or at the end.
  bool onceInOrder(const Code& c, const Body& b);
  // Whether some path gives a bit of `obj` a value twice: it may change and change back within the time step.
  bool twice(const Code& c, const Body& b, uint32_t obj);
  // Nothing the body writes (or only `obj`) is read before every path to the read has written it, bit by bit and
  // element by element. `latch`: a path to the end leaves some of it unwritten. `known`: of the paths that selectors
  // without unknown bits take.
  bool writesFirst(const Code& c, const Body& b, uint32_t obj = kNone32, bool* latch = nullptr, bool known1 = false);
  // The items of a `case` are constants, and every value of the selector is among them.
  bool namesAll(const Code& c, const Instr& in) const;
  // A body that runs to its end whatever happens: no timing control, no task call.
  bool runsThrough(const Code& c);

  bool possible();
  bool mayPlan();

  // A logic gate without delay and with the default strengths is a continuous assignment of
  // its function (7.2, 7.3: a z input reads as x, which the bitwise operators do too).
  void lowerGates();

  // A net that several drivers share, or a bufif gate drives: each `assign` gets a net of its own, and one more
  // assignment puts them together (EOp::Resolve). All must be strong and without delay, and drive the same bits; and
  // nobody may see strengths: a bufif with an unknown enable drives 0 or nothing (7.10.2), which the value x does not
  // say. Weaker constant drivers under them (`pullup`, `tri1`, `assign (weak0, weak1) w = 1`), and the wired nets
  // of 4.6.2, are a kind of that expression.
  std::vector<uint8_t> ranged;  // per object: such a net
  std::vector<uint8_t>
      resolved;  // ... of another type than `wire`, or with a weak driver: it has one strong driver now
  // Whether some net may have two drivers of the same bits, a bufif gate, a pull or a wired type. (Most designs have
  // none: a few comparisons a driver.)
  static bool plainNet(NetType t);
  bool sharesNets() const;
  void lowerTristates();
  // A constant driver weaker than strong: 1 it pulls to 1, 2 to 0, -1 a vector (pullOf); 0: it is none.
  int8_t pulls(uint32_t d, const std::vector<uint32_t>& gateOf, const std::vector<uint32_t>& ownerOf);
  uint8_t pullOf(uint32_t d, const std::vector<uint32_t>& ownerOf, uint32_t bit);
  void dropGates(const std::vector<uint8_t>& gone);

  // ---- the plan ----
  std::vector<Body> bodies;       // per process that has one
  std::vector<Code> flat;         // ... its code with the loops written out
  Senses sense;                   // ... what it waits for: (object, edge)
  std::vector<const char*> why;   // per process: it runs by events (VAMSC_DIG_STATS=3)
  std::vector<Plan::Keep> keeps;  // per process of the sweep: what its text says that it may keep (Plan::keepOf: what
                                  // of that the kernels can hold)
  std::vector<uint8_t> late;      // ... that writes with `<=`
  std::vector<uint8_t>
      earlyClock;  // per object: its edges come before anything else happens in their time step (staysLate)
  std::vector<std::vector<Bits>> assignReads, assignWrites;
  std::vector<uint32_t> ownerOf;  // driver -> its assignment

  // Nets that can have a value of another strength than strong: their type, a driver, a switch, or a
  // port connection to such a net makes them so.
  std::vector<uint8_t> weak;
  uint8_t readsWeak(uint32_t expr);  // 1: such a net; 2: but only one of lowerTristates
  void findWeak();

  bool assignOk(uint32_t id);

  // Every variable the statements of `c` read.
  void markReads(const Code& c, std::vector<uint8_t>& read) const;

  // Whether something dumps the variables, those of functions and tasks too (18.1.2): 1 from before the first call on,
  // that is with a $dumpvars that an `initial` comes to before it waits; 2 perhaps later: what the last call left has
  // to be there.
  uint8_t dumped() const;

  // What a dump may show: everything that some $dumpvars selects.
  void findDumped();

  void spell(const Rewriter& w, uint32_t id,
             std::vector<uint32_t>& to) const;  // an expression as numbers: equal ones have equal values
  // Registers, bits of them, and gates that nobody can see: no statement that depends on them writes anything else.
  // They are not computed: an x in one would keep the kernels in their slower version for nothing.
  struct Seen {
    std::vector<uint64_t> live;  // per object: the bits that matter (of more than 64: all or none)
    struct Given {
      uint32_t expr, at, width, next;  // how far up its value goes, bits; next: the one before of the same object
    };
    std::vector<uint32_t> last;  // per object: the last expression that is written to it, in `given`
    std::vector<Given> given;
    std::vector<uint32_t> todo;
    void give(uint32_t o, uint32_t expr, uint32_t at, uint32_t width) {
      given.push_back({expr, at, width, last[o]}), last[o] = static_cast<uint32_t>(given.size() - 1);
    }
  };
  static bool pure(Sys s) { return s == Sys::Signed || s == Sys::Unsigned || s == Sys::Clog2; }
  bool draws(const Rewriter& w, uint32_t id) const;  // it does more than compute a value
  void see(const Rewriter& w, uint32_t id, uint64_t bits,
           Seen& s);  // `bits` of the value matter (of more than 64: any)
  void dropDead(Rewriter& w);
  // A vector whose bits processes of different clocks write (a ripple counter) becomes a variable for each run of bits
  // that is written as one: then each has one clock, and a bit that wakes a process does not hang on the others.
  void splitVectors(Rewriter& w);

  // `always @(posedge (clk & en))`, `always @(negedge count[2])`: a net of its own has the value of the expression, and
  // its edges are those of the least significant bit (9.7.2). It is a clock that the design makes, then, like any
  // other. Not if one of its values may come and go within a time step, for an edge is one all the same: two statements
  // write what it reads without a wait between them, or two processes that run at once do.
  bool pulses(const Rewriter& w, std::vector<uint32_t> objs) const;
  void edgeNets(Rewriter& w);
  // What a dump shows of a routine that one block alone calls is then a variable of that block (SOp::Show becomes an
  // assignment), and the kernels go on under the dump. Not of several blocks, whose calls have an order, nor in logic
  // that does not always come to it.
  void keepShown(Rewriter& w);
  // Calls and loops written out (rewrite.h).
  void rewrite();

  // Expressions that have a simpler form: `{{0{a}}, b}` (5.1.14), and powers of 2 or of a small constant exponent
  // (5.1.5).
  void simplify();
  bool known1(uint32_t id, uint64_t& v) const;  // the value of a constant without x or z that fits

  // ---- which way everything runs (plan_modes.cpp) ----
  void chooseModes();
  bool drivenOnce(uint32_t o) const;
  void sweepAssigns();
  void tellAssigns();
  void classify(uint32_t i);
  bool isLogic(uint32_t i);
  bool inPlan(uint32_t i) const { return p.mode[i] == Plan::Mode::Group || p.mode[i] == Plan::Mode::Sweep; }
  // What runs beside the plan: threads, tasks and functions.
  std::vector<uint8_t> isProcCode;    // per code: a process's (else a task's or a function's)
  std::vector<uint8_t> threadWrites;  // per object
  void targets(uint32_t lval, std::vector<uint32_t>& out) const;
  std::vector<uint32_t> written(const Code& c, size_t first = 0) const;
  bool comesBack(const Code& c) const;
  size_t afterWait(const Code& c) const;
  template <class Fn>
  void eachBeside(Fn&& fn) const;
  void findThreads();
  void findEarly();
  // Who writes and who reads each variable, among the processes that the plan would run.
  static constexpr uint32_t kLogic = 1u << 31;  // readers from here on: assignments of the sweep ...
  static constexpr uint32_t kOther = kNone32;   // ... and anybody else
  struct Users {
    Lists<std::pair<uint32_t, Bits>> writers;  // (process, what)
    Lists<uint32_t> readers;                   // processes, or kLogic + an assignment, or kOther
    explicit Users(size_t objects);
    void read(uint32_t o, uint32_t who);
  };
  Users findUsers() const;
  bool seesTwice(uint32_t i, const Users& users);
  bool scratch(uint32_t o, const Users& users);
  bool fits(uint32_t i, const Users& users);
  void settleModes();
  void tellModes() const;
  void sweepLate();

  // ---- who may share a variable (plan.cpp) ----
  // Two clocked processes write one variable or memory with `<=`: at the same edges, with the same delay: they are then
  // run in the order of the text (groups), and the last one stands.
  bool atOnce(uint32_t i, uint32_t j, bool mayPrint = false) const;  // mayPrint: j
  bool inTurn(uint32_t i, uint32_t j, uint32_t obj) const;
  // Two clocks, one memory: when both come in one time step, their writes are done as the clocks came
  // (vd_component::ordered). Not from one clock's edge: that would wake both at once.
  bool twoClocks(uint32_t i, uint32_t j, uint32_t obj) const;
  // A clocked process writes a variable with `=`: its value is there before those that `<=` gives. Nobody can tell if
  // only processes of the same edges read it, or a net that hangs on it: they run before the logic settles, and those
  // that come after it in the text stand in one process with it (join). Nor if processes of other edges do, as long as
  // these come at another time (Plan::apart): a clock too may be written so. The groups that it wakes run at once,
  // before what `<=` writes at that edge is there: only if they do not read that.
  using Pairs = std::set<std::pair<uint32_t, uint32_t>>;  // of processes
  Pairs apart;
  bool sameEdge(uint32_t i, uint32_t j) const;
  // The clocked processes behind what process r reads, or behind its clocks too, over the nets.
  std::set<uint32_t> behind(uint32_t r, const Users& users, bool clocksToo = false) const;
  bool unseen(uint32_t obj, uint32_t by, const Users& users);
  bool own1(uint32_t i, const Users& users) const;  // some clock of it is made by the plan's processes or logic
  // Logic that writes with `<=`: its values come after everything else that is active then, and that is how groups see
  // them that are woken in the same time step: they go before the sweep (Plan::late). So the clocks of all who read
  // them have to be such as move before anything has settled, and nobody else may look in the middle of a time step.
  bool staysLate(uint32_t i, const Users& users) const;
  // Clocked processes of the same edges of which one writes with `=` what another reads or writes become one, their
  // statements in the order of the text: what stands behind the assignment reads the new value (11.4.2 leaves the order
  // open; it is that of the processes that are run one by one).
  void join();

  void build();

  // An `always` whose event control names only what nothing writes after time 0 has settled: the inputs of a module
  // that nobody connects, or that are tied to constants. Processes start after that, so it never runs.
  void never();

  // The loops of a thread that only drive a clock (Plan::Clock).
  void clocks(uint32_t code);

  void observe();

  // The logic that node i reads comes from variables of clocked processes, which nobody else writes: then it is
  // evaluated for every value they take, one after the other, and a kernel can keep its value as it keeps theirs.
  void findClocked();
  // A latch that the kernels can hold: variables, of its own, that no thread writes once it has waited.
  template <class Nodes, class Writers>
  bool ownLatch(uint32_t i, const Nodes& nodes, const Writers& writers) {
    findClocked();
    for (const Bits& w : nodes[i].out) {
      if (k.objects[w.obj].count != 1 || (clocked[w.obj] & 2)) return false;
      for (auto& [bits, j] : writers[w.obj])
        if (j != i) return false;
    }
    return !nodes[i].out.empty();
  }
  template <class Nodes, class Writers>
  bool registersAlone(uint32_t i, const Nodes& nodes, const Writers& writers) {
    findClocked();
    for (const Bits& w : nodes[i].out) {
      if (k.objects[w.obj].count != 1 || k.objects[w.obj].width > 64) return false;
      for (auto& [bits, j] : writers[w.obj])
        if (j != i) return false;
    }
    std::set<uint32_t> seen{i};
    std::vector<uint32_t> todo{i};
    while (!todo.empty()) {
      const uint32_t at = todo.back();
      todo.pop_back();
      for (const Bits& r : nodes[at].in) {
        if (writers[r.obj].empty() && clocked[r.obj] != 1) return false;
        for (auto& [bits, j] : writers[r.obj])
          if (seen.insert(j).second) todo.push_back(j);
      }
    }
    return true;
  }
  std::vector<uint8_t> clocked;  // per variable: 1 a clocked process writes it, 2 somebody else
  // The nodes of a graph from which some way leads back (Tarjan's components, without recursion).
  static std::vector<uint8_t> inLoops(const std::vector<std::vector<uint32_t>>& next);

  // The units: those with an event each in the order they were bound, then the others in dependency
  // order (longest path from the inputs; a loop is entered at its first member), equal shapes
  // of one level next to each other.
  void order();

  void groups();
};

}  // namespace vams::dig::planning
