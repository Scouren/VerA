// The generator of a component's program (digital_flow.cpp says how the program works): what it knows, for the files
//   digital_flow.cpp          what there is to do: costs, clocks of its own, the cut into parts; the order of the work
//   (`make`) digital_flow_layout.cpp   shared logic, the state's layout, who reads what, the turns of the parts
//   digital_flow_parts.cpp    the functions: parts, commits, logic, steps, edges, windows, views
#pragma once
#include <set>
#include <string>
#include <vector>

#include "digital_flow_body.h"
#include "vams/dig/rewrite.h"
#include "vams/dig/trial.h"

namespace vams::be::cyc {

using Bits = std::vector<uint64_t>;  // of parts
inline void setBit(Bits& b, uint32_t i) {
  if (b.size() <= i / 64) b.resize(i / 64 + 1, 0);
  b[i / 64] |= uint64_t(1) << i % 64;
}

inline bool hasBit(const Bits& b, uint32_t i) {
  return b[i / 64] >> i % 64 & 1;
}
inline bool addBit(Bits& b, uint32_t i) {  // false: it was there
  const uint64_t was = b[i / 64];
  b[i / 64] |= uint64_t(1) << i % 64;
  return b[i / 64] != was;
}

struct Enable {  // of a latch: this bit, when it is 1 (`high`) or 0
  uint32_t obj = kNone32;
  bool high = true;
  bool operator==(const Enable&) const = default;
};

struct Part {
  uint32_t group = kNone32;  // of its processes; kNone32: logic
  uint32_t scope = 0, cost = 0;
  Enable open;  // logic: all of its units are latches with this enable
  std::vector<uint32_t> procs, units, regs;
  uint32_t from = 0, to = 0;      // its registers' bytes
  uint32_t place = 0;             // its turn: a bit of the marks
  std::vector<uint32_t> shadows;  // registers whose new value waits: somebody after it reads them ...
  uint32_t wordAt = 0;            // (of single bits) all of them, as they were
  uint32_t shadowAt = 0;          // ... here, at the same distances as at `from`
  std::set<uint32_t> late;        // memories that somebody after it reads
  struct Log {                    // a write of a word of one of these, until all parts have run
    uint32_t mem, on, at, a, b, bits;
  };
  std::vector<Log> log;
  FlowBody::Reads reads;           // of both versions
  bool stops[2] = {false, false};  // the fast version can meet something unknown
  std::vector<uint8_t> again[2];   // FlowBody::late, per version
  // A branch of a process that may well not be taken: what is read there alone does not matter
  // to a part whose last run did not come there (the marks: `openAt`).
  FlowBody::Place guard;
  bool guarded = false;
  std::set<uint32_t> insideRegs, insideWires;  // read there alone
  LLVMValueRef fast = nullptr, slow = nullptr, commit[2] = {nullptr, nullptr};
  std::vector<uint32_t> says;                // its processes with system tasks ...
  std::vector<size_t> tasks;                 // ... these, in `out.says`
  LLVMValueRef ask[2] = {nullptr, nullptr};  // ... and whether this cycle comes to one: per version
};

struct Flow : FlowBody {
  using FlowBody::FlowBody;
  static constexpr uint32_t kWhole = 1200;  // a component that costs more is cut into parts
  std::string name;
  const char test = testSwitch("VERA_DIG_FLOW");  // 3: the slow version alone; 4: everything in parts; 6: a part per
                                                  // instance, and one function for equal ones, however small
  bool split = false;
  std::vector<Part> parts;  // the logic first, in the order of evaluation
  uint32_t numLogic = 0;

  // ---- what there is to do ----
  uint32_t cost(uint32_t id) const;  // of an expression, in instructions, roughly
  uint32_t cost(const Code& code) const;
  uint32_t unitCost(uint32_t u) const;

  // ---- what a trial run has shown (vams/dig/trial.h) ----
  static std::array<uint32_t, 3> keyOf(const Instr& in) { return {in.scope, in.node, static_cast<uint32_t>(in.op)}; }
  struct Weight {
    double cost = 0, missed = 0;  // of one run: instructions, branches that go another way than expected
    double often = 0;             // how often it comes to the most frequent statement that not every run comes to
  };
  // Of a process: `each` gets its statements with their share of the runs.
  template <class Fn>
  Weight weigh(const Code& code, Fn&& each) const {
    std::map<std::array<uint32_t, 3>, uint32_t> copies;
    for (const Instr& in : code.ins) ++copies[keyOf(in)];
    auto times = [&](const Instr& in) {
      auto it = k.seen->statements.find(keyOf(in));
      return it == k.seen->statements.end() ? dig::TrialRun::Statement() : it->second;
    };
    double runs = 1;  // (what waits at its head is not run where a plan wakes the process)
    for (uint32_t pc = 0; pc < 2 && pc < code.ins.size(); ++pc)
      runs = std::max(runs, double(times(code.ins[pc]).times) / copies[keyOf(code.ins[pc])]);
    Weight w;
    for (const Instr& in : code.ins) {
      const dig::TrialRun::Statement t = times(in);
      const double share = std::min(1.0, double(t.times) / copies[keyOf(in)] / runs);
      uint32_t own = 0;
      if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::JumpIfNot) own = cost(in.b) + 1;
      if (in.op == SOp::Case) own = cost(in.a) + 2;
      w.cost += share * own, w.missed += double(t.missed) / copies[keyOf(in)] / runs;
      if (own && share < 0.97) w.often = std::max(w.often, share);
      if (own) each(in, share);
    }
    return w;
  }
  struct Load {
    double cost = 0, missed = 0;  // of a run
    double share = 1;             // of the cycles in which it has to run
    std::vector<uint32_t> units;  // of the logic below it
  };
  // What a part reads, over the logic below it.
  struct Below {
    std::vector<uint32_t> units;
    std::vector<uint64_t> first,
        all;  // the turns of the trial run in which something of it changed; first: of what the
              // part reads in (nearly) every run
  };
  Below below(const std::vector<std::set<uint32_t>>& objs);
  // `ps` together, each with the logic that it alone reads. What several read is evaluated when it changes, whoever of
  // them runs: `common`, if not null, gets its cost.
  std::vector<Load> loadsOf(const std::vector<const Part*>& ps, double* common = nullptr);

  // ---- clocks of the design's own ----
  uint32_t bitOf(uint32_t group) const { return k.plan.bitOf(group); }  // in `fired`
  bool beyond(uint32_t group) const { return k.plan.wide() && group >= 31; }
  uint32_t numBeyond() const { return k.plan.wide() ? static_cast<uint32_t>(k.plan.groups.size()) - 31 : 0; }
  LLVMValueRef wokenPtr(uint32_t group) { return bytePtr(st, out.wokenAt + 8 * uint64_t((group - 31) / 64)); }
  struct Clock {
    uint32_t obj = 0;
    bool net = false, outside = false;                 // outside: hangs on inputs
    uint32_t last = 0;                                 // where the state keeps what it was
    std::vector<std::pair<uint32_t, uint8_t>> senses;  // (group, edge)
    uint32_t window = kNone32;                         // of `windows`
  };
  std::vector<Clock> clocks;
  // Clocks whose values lie side by side in the state, a byte each, and in the same order their unknown bits and what
  // they were: one comparison of vectors looks at all of them.
  struct ClockWindow {
    uint32_t at = 0, plane = 0, last = 0, bytes = 0;
    bool net = false;
  };
  std::vector<ClockWindow> windows;
  void seatClocks(uint32_t lasts, const std::function<uint32_t(uint64_t)>& room);
  LLVMValueRef lookAtWindow(uint32_t window);
  uint32_t influences = 0;  // the groups after which a clock can have changed
  // What the clock `o` hangs on, over the nets, by the bits that are read of each: `fn(object)`.
  template <class Fn>
  void behind(uint32_t o, Fn&& fn) {
    std::set<std::array<uint32_t, 3>> seen;
    std::function<void(uint32_t, uint32_t, uint32_t)> from = [&](uint32_t obj, uint32_t lo, uint32_t w) {
      if (!seen.insert({obj, lo, w}).second) return;
      fn(obj);
      if (d.cls[obj] != Class::Net) return;
      for (uint32_t u : d.drivers[obj]) {
        const Plan::Unit& un = k.plan.units[u];
        if (un.proc) {
          for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
            for (uint32_t r : ds) from(k.rep(r), 0, k.objects[k.rep(r)].width);
        } else if (k.objects[obj].count != 1 || c.drives(u, obj, 0, lo, w)) {
          eachBits(k.assigns[un.id].expr, from);
        }
      }
    };
    from(o, 0, k.objects[o].width);
  }
  void eachBits(uint32_t id, const std::function<void(uint32_t, uint32_t, uint32_t)>& fn)
      const;  // (object, first bit, bits) that an expression reads
  void findClocks();

  // ---- parts ----
  // A part of its own is worth its price if it rests in enough of the cycles: what is marked and asked when it runs
  // costs about as much as kPart instructions, a branch taken the wrong way kMissed. The others are one; and all are,
  // if what they save does not pay for the turns of a component in parts (kSplit) and for the logic between them (kWire
  // a unit).
  static constexpr size_t kMostCode = 100000;  // instructions of one part: LLVM's time grows faster than that
  // The text of the busy processes that are one part: some 50,000 instructions with the logic that they read, where that is as much
  // again. Where it is more, emitFlow comes again with less.
  static constexpr uint32_t kMostJoined = 12000, kLeastJoined = 20;
  uint32_t mostJoined = kMostJoined;
  bool mayShare = true;
  static constexpr double kPart = 50, kWire = 6, kMissed = 80, kChosen = 1.5, kSplit = 200, kMemory = 160;
  void joinBusy(std::vector<Part>& ps, bool must);
  // What a cycle costs: this program, and the same with every statement carried out and the values chosen afterwards
  // (the lanes' code with one lane: no branch to miss, but all of the text each time).
  std::pair<double, double> costs();
  void cut();
  // Units that may keep their value and that a view reads: somebody has to evaluate them in every cycle.
  std::vector<uint32_t> viewed;
  uint32_t movedAt = 0;  // a byte: some of these have changed since the last look at them
  std::set<uint32_t>
      clocking;  // logic that is a clock: evaluated when what it reads changes, not whenever somebody looks for an edge
  void findViewed();
  // Logic that several parts read: evaluated once, if doing it for each of them costs more than once and a place in the
  // state (its value compared with what it was, stored, and those who read it marked).
  void findShared();
  // The units with a place that the evaluation of u reads (itself, too, in a loop of one).
  Enable enableOf(uint32_t u) const;
  Part* latchesBefore(std::vector<Part>& logic, size_t from, uint32_t u, const Enable& open,
                      std::map<uint32_t, std::set<uint32_t>>& below, const std::set<uint32_t>& kept);
  static std::set<uint32_t> keptBelow(uint32_t u, std::map<uint32_t, std::set<uint32_t>>& below,
                                      const std::set<uint32_t>& kept);
  // A unit that may keep its value is evaluated for every value of what it reads, if that changes with the cycles
  // alone.
  bool hangsOnRegisters(uint32_t u);
  // One bit made of several outside the instance that reads it: `.valid(a & b[3])`.
  bool border(uint32_t u, const Part& p) const;
  // The fast version always knows its value: nothing in it can be unknown when no register is.
  std::map<uint32_t, bool> steadyUnit;
  bool steady(uint32_t u);

  // ---- layout ----
  // The state: a header; the registers (`cur`), a part's side by side, whole vectors for each; their
  // unknown bits; in one piece: the same again, a copy of the first for the cycles that give up; shared
  // logic and its unknown bits; the memories; what waits, and copies of the parts that can give up.
  enum Header : uint32_t {
    kUnknown = 0 /* some register has unknown bits */,
    kHold = 8 /* cycles of the slow version at a time */,
    kLeft = 16 /* ... still to do */,
    kTicks = 24,
    kStopped = 32 /* the tick at which it began */,
    kFresh = 40,
    kInputs = vd_component::kUnknownInputs,
    kInputsWere = 56
  };
  uint32_t regBytes = 0, actAt = 0;
  uint32_t firstPlace() const { return (numLogic + 63) / 64 * 64; }  // of the processes' parts; the logic comes first
  uint32_t places1() const { return firstPlace() + static_cast<uint32_t>(parts.size()) - numLogic; }
  uint32_t actWords() const { return (places1() + 63) / 64; }
  void layout();
  std::vector<std::vector<uint32_t>> views;  // of `c.outs`, by index
  std::vector<size_t> viewFields;            // per view: where its fields begin, two for each of these (Out, OutX)
  std::vector<uint8_t> rests;                // per view: what it hangs on rests in most cycles
  std::vector<uint32_t> ranks;               // per view: FlowBody::lent
  std::vector<uint8_t> lends;                // per `c.outs`: other views read it, they do not compute it again
  void cutViews();
  void layoutViews(const std::function<uint32_t(uint64_t)>& room);
  void unlessMoved(LLVMBasicBlockRef go);
  uint32_t regsAt = 0;
  uint64_t stateEnd = 0;  // (logs and copies of the inputs come after it, found while the code is made)
  uint32_t more(uint32_t bytes, uint32_t align);

  // ---- marks ----
  LLVMValueRef actPtr(uint32_t w) { return bytePtr(st, actAt + 8 * uint64_t(w)); }
  void mark(const Bits& who);
  struct Readers {  // parts: `open` read it behind their guard alone
    Bits always, open;
    auto operator<=>(const Readers&) const = default;
    bool empty() const { return always.empty() && open.empty(); }
  };
  std::vector<Readers> regReaders;
  std::vector<std::set<uint32_t>> memWriters;  // parts, from `numLogic` on; several: one of each group
  std::vector<Bits> memReaders;
  std::map<uint32_t, Readers> wireReaders;
  std::map<uint32_t, Bits> inputReaders;
  void findReaders();
  // The guard of a part: of the branches of its processes (the texts of the function being made)
  // the one behind which it reads most of what others write, the deeper ones sooner.
  void findGuard(Part& p);
  // The turns of the parts: readers before writers, as far as that goes (the heuristic of Eades, Lin
  // and Smyth: what only reads the others first, what only is read last, else the one that gains most).
  void arrange();

  // ---- functions ----
  // What part p computes; false: it met something unknown, and nothing has changed.
  LLVMValueRef partFunction(Part& p, uint32_t number, bool isSlow, bool isTrial);
  LLVMValueRef shadowPtr(const Part& p, uint32_t r, bool plane);
  static uint32_t span(const Part& p) { return (p.to - p.from + 63) / 64 * 64; }
  Site siteOfLog(const Part::Log& l);
  // A bit per part: its new values wait (they may have unknown bits); it has come to its guard; it
  // must run in its slow version.
  uint32_t maskAt = 0;  // stepFunction
  uint32_t pendAt = 0, murkyAt = 0, openAt = 0, dimAt = 0;
  LLVMValueRef bitWord(uint32_t base, const Part& p) { return bytePtr(st, base + 8 * uint64_t(p.place / 64)); }
  void putBit(uint32_t base, const Part& p, LLVMValueRef on);
  // At the end of a slow version: whether the next run has to be one, too.
  void settleDim(const Part& p);
  LLVMValueRef opened = nullptr;  // an i1 cell
  template <class Fn>
  void when(LLVMValueRef cond1, Fn&& then1) {
    LLVMBasicBlockRef then = block(), done = block();
    LLVMBuildCondBr(B(), cond1, then, done);
    to(then);
    then1();
    LLVMBuildBr(B(), done);
    to(done);
  }
  // What changed, by who reads it: one word (not 0: something did) for all registers with the same readers.
  // (Of several equal parts: with the same readers in each.)
  std::map<std::vector<Readers>, LLVMValueRef> accs, dims;  // dims: ... and has an unknown bit now
  LLVMBasicBlockRef top = nullptr;  // where the function's code begins: what is written there is written every time
  void changes1(uint32_t r, V v, LLVMValueRef was, LLVMValueRef wasB);
  void dim(const std::vector<Readers>& who, LLVMValueRef some);
  void markChanges();

  // ---- equal parts (digital_flow_twins.cpp) ----
  // Parts that differ only in the places of what they read and write and in the values of some constants have one function, with a row of a
  // table for each: most of a place is the same distance from the same place of another part, so a row is short.
  struct Twins {
    std::vector<uint32_t> members;            // parts; the functions are made for the first
    std::vector<std::vector<uint32_t>> refs;  // per member, in the same order: of `c.refs`: registers, memories, inputs
    std::vector<std::vector<uint32_t>> units;  // ... the logic that it makes or reads
    std::vector<std::vector<uint64_t>> consts;
    std::map<uint32_t, uint32_t> constN;               // the first member's expressions of Design::loose -> in `consts`
    std::map<uint32_t, uint32_t> refN, unitN;          // ... a ref, a unit -> in `refs`, `units`
    std::map<uint32_t, std::vector<uint32_t>> inputs;  // ... the first word of an input -> that of each member
    struct Span {
      uint32_t to = 0, by = 0;  // `by`: in `moves`
    };
    std::map<uint32_t, Span> spans;  // the first member's places, by where they begin
    std::map<std::vector<uint64_t>, uint32_t> moves,
        columns;  // what each member has: distances; the columns of the table
  };
  std::vector<Twins> twins;
  std::vector<std::pair<uint32_t, uint32_t>> twinOf;  // per part: of `twins`, and which member; kNone32: of none
  Twins* shared = nullptr;                            // the function being made is for these
  std::vector<LLVMValueRef> columnHere, moveHere;     // ... what it has loaded of its row; the state, so far on
  std::vector<uint32_t> madeBy;                       // per unit with a place: its part
  std::vector<uint32_t> wholes;  // per scope: the instance that is one part with all below it; empty: nothing repeats
  void findWholes(const std::vector<uint32_t>& units);  // `units`: all the logic that the component reads
  // The chosen units as parts: those of one instance together that read nothing of each other (`below`).
  std::vector<Part> logicOfWholes(const std::vector<uint32_t>& chosen,
                                  const std::function<std::set<uint32_t>&(uint32_t)>& below) const;
  void findTwins();
  static std::string keyOf(Shape& s);
  Twins twinsOf(const std::vector<std::pair<uint32_t, Shape>>& all) const;  // (part or view, its shape)
  std::vector<Twins> equalViews;                                            // `members`: views
  void findEqualViews();
  bool viewFunctions(Twins& t);  // false: not worth it
  void seatRefs(Twins& t);
  void shareTrial();    // what the trial run of the first has found holds for the others
  void shareShadows();  // what waits in one of them waits in all
  void seatTwins(Twins& t);
  void span(Twins& t, uint32_t from, uint32_t bytes, const std::function<uint64_t(uint32_t)>& of);
  void share(Twins* t, bool isTrial);  // the functions made from here on are for these; null: for one part
  LLVMValueRef column(const std::function<uint64_t(uint32_t)>& of);
  LLVMValueRef column(const std::vector<uint64_t>& values);
  LLVMValueRef farPtr(LLVMValueRef distance) { return LLVMBuildGEP2(B(), x.i8, st, &distance, 1, ""); }
  std::vector<LLVMTypeRef> rowTy() const {
    return twins.empty() ? std::vector<LLVMTypeRef>() : std::vector<LLVMTypeRef>{x.ptr};
  }
  LLVMValueRef rowsGlobal = nullptr;
  LLVMValueRef rowTable();                              // per place: the part's row
  uint32_t moreOfEach(uint32_t bytes, uint32_t align);  // `more`, for each of them; that of the first
  void logOfEach(const Part::Log& l);
  enum class Kind : uint8_t { Reg, Mem, Wire };
  std::vector<Readers> whoReads(Kind kind, uint32_t id);
  void markMem(uint32_t mem);
  void markFor();  // markChanges, for several parts
  void markWords(const std::vector<Readers>& who, LLVMValueRef some, uint32_t base, bool guarded);

  // The values of part p that wait go to their registers and memories.
  LLVMValueRef commitFunction(Part& p, uint32_t number, bool isSlow);
  LLVMValueRef finish(Part& p);

  // Logic whose event control does not name all that it reads (Keep::Listed) opens when what it names has another value
  // than the last time: the state keeps that.
  struct Listed {
    uint32_t expr, at, plane;
  };
  std::map<uint32_t, std::pair<uint32_t, std::vector<Listed>>>
      shorts;  // unit -> (where the state says that it was not looked at since it began; what it names)
  const std::pair<uint32_t, std::vector<Listed>>* listed(uint32_t u);
  // Shared logic: into its places; who reads what changed is marked (they come later: other logic, or processes).
  LLVMValueRef logicFunction(Part& p, uint32_t number, bool isSlow, bool isTrial);

  void copy(uint32_t from, uint32_t to1, uint32_t bytes);
  void whole(LLVMValueRef f, std::vector<LLVMValueRef> more1,
             LLVMValueRef* result = nullptr);  // a call of one of these functions
  LLVMValueRef call(LLVMValueRef f, std::vector<LLVMValueRef> args = {});
  // The system tasks of a process of part p.
  std::map<size_t, uint32_t> flatPc;  // per task: its statement in the code with the loops written out
  void findTasks(Part& p, uint32_t pi);
  // Whether this component can evaluate an expression that is not among those of its processes.
  bool known(uint32_t id) const;
  // Whether the processes of part p that have system tasks come to one in this cycle, a byte each (`out.says`). False:
  // the fast version met something unknown on the way.
  LLVMValueRef askFunction(Part& p, uint32_t number, bool isSlow);
  // vd_component::check: 2 when the next cycle of the groups `fired` comes to a system task, else 1. Nothing of the
  // state changes but what is made from the inputs and the registers anyway. A part that is not marked comes to what it
  // came to the last time.
  LLVMValueRef checkFunction(LLVMValueRef wake, LLVMValueRef logic);

  // Every part has to run, and nothing waits.
  LLVMValueRef undoFunction();
  LLVMValueRef tableOf(const char* suffix, auto&& of);  // a function per place
  // One cycle of the groups `fired`. `logicOnly`: only the shared logic that is marked.
  LLVMValueRef stepFunction(bool logicOnly);
  // The marked logic of a design with latches or loops, in the order of Kernel::runSweep: up through the units, and
  // again while any is marked.
  template <class Run, class Lowest>
  void settleLogic(Run&& run1, Lowest&& lowest) {
    const uint32_t n = (numLogic + 63) / 64;
    LLVMValueRef turns = cell(x.i64, x.ci64(0)), ahead = cell(x.i64, nullptr);
    LLVMBasicBlockRef again = block("again"), over = block("over");
    LLVMBuildBr(B(), again);
    to(again);
    for (uint32_t w = 0; w < n; ++w) {
      LLVMBasicBlockRef look = block("logic"), go = block("go"), done = block("done");
      store(x.ci64(~uint64_t(0)), ahead);
      LLVMBuildBr(B(), look);
      to(look);
      LLVMValueRef all = load(x.i64, actPtr(w)), m = And(all, load(x.i64, ahead));
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, m, x.ci64(0)), go, done);
      to(go);
      LLVMValueRef i = lowest(m), bit = LLVMBuildShl(B(), x.ci64(1), i, "");
      store(Xor(all, bit), actPtr(w));
      store(LLVMConstNull(x.i64), ahead);
      store(LLVMBuildNot(B(), LLVMBuildOr(B(), bit, LLVMBuildSub(B(), bit, x.ci64(1), ""), ""), ""), ahead);
      run1(LLVMBuildAdd(B(), i, x.ci64(64 * uint64_t(w)), ""));
      LLVMBuildBr(B(), look);
      to(done);
    }
    LLVMValueRef left = nullptr;
    for (uint32_t w = 0; w < n; ++w) left = Or(left, load(x.i64, actPtr(w)));
    LLVMBasicBlockRef more1 = block("more"), stuck = block("stuck");
    if (!left) left = x.ci64(0);
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, left, x.ci64(0)), more1, over);
    to(more1);
    LLVMValueRef t = LLVMBuildAdd(B(), load(x.i64, turns), x.ci64(1), "");
    store(t, turns);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, t, x.ci64(50000)), again,
                    stuck);  // (Kernel::eventBudget: a thousand statements each)
    to(stuck);
    uint32_t node = 0;
    for (uint32_t i = 0; i < numLogic && !node; ++i)
      if (const Plan::Unit& un = k.plan.units[parts[i].units[0]]; true)
        node = un.proc ? k.codes[k.processes[un.id].first].ins[0].node : k.assigns[un.id].node;
    LLVMTypeRef type = LLVMFunctionType(x.voidTy, &x.i32, 1, 0);
    LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_stuck"), args[] = {x.ci32(node)};
    LLVMBuildCall2(B(), type, f ? f : LLVMAddFunction(x.mod, "vd_stuck", type), args, 1, "");
    LLVMBuildBr(B(), over);
    to(over);
  }
  void lookForUnknown();  // is anything left that the fast version could not hold?
  // One cycle of a component in one piece, by one version or the other.
  LLVMValueRef tickFunction(LLVMValueRef fast, LLVMValueRef other);
  bool fastStops = false;
  // Which groups the design's own clocks wake: what they are against what they were. `which`: 1 the
  // registers, 2 the logic, 3 both.
  // Of a design with latches or loops: first all the shared logic, which is right from then on.
  void lookAtClock(const Clock& clock, Body& mine, LLVMValueRef mask);
  LLVMValueRef edgesFunction(LLVMValueRef wake, LLVMValueRef logic);
  // The inputs that are not what they were mark who reads them; and the start.
  LLVMValueRef wakeFunction(LLVMValueRef undo);
  // The groups the design's own clocks wake after `fired` ran, and those they wake.
  void chain(LLVMValueRef edges, LLVMValueRef tick, LLVMValueRef fired);
  // `cycles` cycles of the groups `fired`. `alone`: nothing else is to happen meanwhile, so the
  // groups that the design's own clocks wake run too.
  // Stops before a cycle that comes to a system task (`check`), but for the first.
  LLVMValueRef runFunction(const std::string& suffix, bool alone, LLVMValueRef wake, LLVMValueRef tick,
                           LLVMValueRef edges, LLVMValueRef check1);
  // One cycle of the groups `fired`, and of those that they wake; the inputs are what they were.
  LLVMValueRef stepOf(LLVMValueRef tick, LLVMValueRef edges);
  // Whole periods of a clock (vd_steps): each step gives it a value, which wakes groups.
  LLVMValueRef windowFunction(LLVMValueRef wake, LLVMValueRef tick, LLVMValueRef edges);
  // Nets that others read (Shape::outs), when somebody looks.
  LLVMValueRef viewFunction(uint32_t part);
  LLVMValueRef endView();

  void tellLayout();  // VERA_DIG_STATS=4: where everything lies in the state

  FlowKernel make(const std::string& prefix);
  // fn(part, its number), from `from` on; of equal parts for the first alone, with `shared` set.
  template <class Fn>
  void forParts(bool isTrial, uint32_t from, Fn&& fn) {
    for (uint32_t i = from; i < parts.size(); ++i) {
      const auto [t, m] = i < twinOf.size() ? twinOf[i] : std::pair(kNone32, 0u);
      if (t != kNone32 && m) continue;
      share(t == kNone32 ? nullptr : &twins[t], isTrial);
      fn(parts[i], i);
    }
    share(nullptr, false);
  }
  // The slow version of a component in one part says itself what it left unknown.
  LLVMValueRef wrapSlow(LLVMValueRef f);
};
}  // namespace vams::be::cyc
