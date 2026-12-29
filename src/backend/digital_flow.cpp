// The kernel of a component that has no equals (digital_cycle.cpp has those with many): its
// clocked processes and the logic they read as one program (digital_flow_body.h makes the code
// of each). The registers stay in memory, each at its place: a processor has too few of its own,
// and moving values between them costs more than the loads.
//
// A small one is a single function per cycle. A process writes a register where the statement
// stands; who reads it later in the same cycle has loaded it before (`old`).
//
// A large one, or one with several clocks, is cut into *parts*: the processes of a module instance
// with one edge list, or logic that several of them read. A part is a function that writes its
// registers in place and marks who reads what has changed. A part that is not marked would compute
// what it did before: it is passed over, and most of a large design is, in most cycles. What is
// read under a condition alone (the data beside a `valid`) marks only those that came there
// the last time they ran.
//
// All parts of a cycle have to see the registers as they were. So who reads a register runs before
// who writes it (`arrange`): against the flow of a pipeline. Where the parts go round in a circle some
// register's new value waits beside it (`shadows`) until all have run (`commit`).
//
// Clocks that the design makes itself (a divider, a gate) are followed here too: after a cycle
// `edges` says which groups they wake, and those run next, as in the event queue: with the
// logic settled, all on the same state.
//
// Of the two versions of the code the fast one runs while no register has an unknown bit; when it
// gives up, the slow one does that cycle. In a component of one part `tick` chooses, and stays with the
// slow one longer each time. Of several parts each has its own choice (`dimAt`): the slow version as
// long as something it reads or writes is unknown, so an x that never goes away costs its readers alone.
#include <cmath>
#include <numeric>

#include "digital_flow_body.h"
#include "vams/dig/rewrite.h"
#include "vams/dig/trial.h"

namespace vams::be::cyc {
namespace {

using Bits = std::vector<uint64_t>;  // of parts
void setBit(Bits& b, uint32_t i) {
  if (b.size() <= i / 64) b.resize(i / 64 + 1, 0);
  b[i / 64] |= uint64_t(1) << i % 64;
}

struct Part {
  uint32_t group = kNone32;  // of its processes; kNone32: logic
  uint32_t scope = 0, cost = 0;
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
  const char test = std::getenv("VAMSC_DIG_FLOW") ? std::getenv("VAMSC_DIG_FLOW")[0]
                                                  : 0;  // 3: the slow version alone; 4: everything in parts
  bool split = false;
  std::vector<Part> parts;  // the logic first, in the order of evaluation
  uint32_t numLogic = 0;

  // ---- what there is to do ----
  uint32_t cost(uint32_t id) const {  // of an expression, in instructions, roughly
    const Expr& e = k.exprs[id];
    const uint32_t own = e.width > 64 ? wordsOf(e.width) : 1;
    auto list = [&](uint32_t at) {
      uint32_t n = 0;
      for (uint32_t i = 0; i < k.extra[at]; ++i) n += cost(k.extra[at + 1 + i]) + own;
      return n;
    };
    switch (e.op) {
      case EOp::Const: return 0;
      case EOp::Read: return 1;
      case EOp::ReadElem: return 4;
      case EOp::Concat:
      case EOp::Resolve: return list(e.a);
      case EOp::SysCall: return list(e.b);
      case EOp::Repl: return cost(e.b) + own;
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize:
      case EOp::PartSel: return cost(e.a) + own;
      case EOp::Cond: return cost(e.a) + cost(e.b) + cost(e.c) + own;
      case EOp::Div:
      case EOp::Mod:
      case EOp::Pow: return cost(e.a) + cost(e.b) + 25 * own;
      default: return cost(e.a) + cost(e.b) + own;
    }
  }
  uint32_t cost(const Code& code) const {
    uint32_t all = 0;
    for (const Instr& in : code.ins) {
      if (in.op == SOp::Assign || in.op == SOp::AssignNB) all += cost(in.b) + 1;
      if (in.op == SOp::JumpIfNot) all += cost(in.b) + 1;
      if (in.op == SOp::Case) all += cost(in.a) + code.caseTables[in.b][0] / 2;
    }
    return all;
  }
  uint32_t unitCost(uint32_t u) const {
    const Plan::Unit& un = k.plan.units[u];
    return un.proc ? cost(d.codeOf(un.id)) : cost(k.assigns[un.id].expr);
  }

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
  };
  Load loadOf(const Part& p) {
    Load l;
    std::vector<uint64_t> first(k.seen->words), all(k.seen->words), edges(k.seen->words);
    std::set<uint32_t> units, objs[2];
    std::vector<uint32_t> todo;
    double often = 0;
    auto from = [&](uint32_t expr, uint32_t which) {
      eachRead(k, expr, [&](uint32_t o, uint32_t) { objs[which].insert(k.rep(o)); }, [](const Expr&) {});
    };
    for (uint32_t pi : p.procs) {
      const Code& code = d.codeOf(pi);
      const Weight w =
          weigh(code, [&](const Instr& in, double share) { from(in.op == SOp::Case ? in.a : in.b, share < 0.97); });
      l.cost += w.cost, l.missed += w.missed, often = std::max(often, w.often);
    }
    std::set<uint32_t> done;
    for (uint32_t which = 0; which < 2; ++which)
      for (uint32_t o : objs[which]) {
        k.seen->add(all, o);
        if (!which) k.seen->add(first, o);
        todo.push_back(o);
      }
    while (!todo.empty()) {  // the logic below
      const uint32_t o = todo.back();
      todo.pop_back();
      if (!done.insert(o).second || d.cls[o] != Class::Net) continue;
      for (uint32_t u : d.drivers[o]) {
        if (units.insert(u).second) {
          const Plan::Unit& un = k.plan.units[u];
          if (un.proc) {
            const Weight w = weigh(d.codeOf(un.id), [](const Instr&, double) {});
            l.cost += w.cost, l.missed += w.missed;
          } else {
            l.cost += unitCost(u);
          }
        }
        d.eachInput(u, [&](uint32_t r) { todo.push_back(k.rep(r)); });
      }
    }
    for (uint32_t o = 0; o < k.objects.size(); ++o)
      for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s)
        if (s->target == p.group) {
          const std::vector<uint64_t> e = k.seen->edges(o, s->edge);
          for (uint32_t i = 0; i < edges.size(); ++i) edges[i] |= e[i];
        }
    const auto [n, with] = k.seen->share(edges, all);
    const auto [n1, with1] = k.seen->share(edges, first);
    if (n >= 8) l.share = std::min(double(with) / n, double(with1) / n + often);
    return l;
  }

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
  };
  std::vector<Clock> clocks;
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
      const {  // (object, first bit, bits) that an expression reads
    const Expr& e = k.exprs[id];
    if (e.op == EOp::Read || e.op == EOp::ReadElem) fn(k.rep(e.a), 0, k.objects[k.rep(e.a)].width);
    int64_t lo = static_cast<int32_t>(e.b);
    uint64_t v = 0;
    if (e.op == EOp::BitSel)
      lo = Design::value(k, e.b, v) ? elab::dimAt(k.extra, e.c).offset(static_cast<int64_t>(v)) : -1;
    if ((e.op == EOp::BitSel || e.op == EOp::PartSel) && k.exprs[e.a].op == EOp::Read && lo >= 0 &&
        lo + int64_t(e.width) <= int64_t(k.exprs[e.a].width))
      return fn(k.rep(k.exprs[e.a].a), static_cast<uint32_t>(lo), e.width);
    dig::children(k, e, [&](uint32_t c1) { eachBits(c1, fn); });
  }
  void findClocks() {
    std::map<uint32_t, uint32_t> writer;  // object -> the groups that write it
    std::map<uint32_t, std::set<uint32_t>> writers;
    for (auto& [pi, g] : c.procs)
      for (const Instr& in : d.codeOf(pi).ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a,
                   [&](const LVal& l) { writer[k.rep(l.obj)] |= 1u << bitOf(g), writers[k.rep(l.obj)].insert(g); });
    for (uint32_t o = 0; o < k.objects.size(); ++o) {
      if (d.cls[o] != Class::State && d.cls[o] != Class::Net) continue;
      Clock x1;
      x1.obj = o, x1.net = d.cls[o] == Class::Net;
      for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s)
        if (s->target < k.plan.groups.size()) x1.senses.emplace_back(s->target, s->edge);
      if (x1.senses.empty()) continue;
      if (k.objects[o].count != 1) throw Refuse{"a clock that is an array"};
      behind(o, [&](uint32_t obj) {
        if (auto it = writer.find(obj); it != writer.end()) influences |= it->second;
        if (d.cls[obj] == Class::Ext) x1.outside = true, (x1.net ? void(out.clockInputs.insert(obj)) : void());
      });
      clocks.push_back(std::move(x1));
    }
    // A group that can wake itself, at once or through others: that could go on for ever.
    std::map<uint32_t, std::set<uint32_t>> wakes;
    for (const Clock& x1 : clocks) {
      std::set<uint32_t> by;
      behind(x1.obj, [&](uint32_t obj) {
        if (auto it = writers.find(obj); it != writers.end()) by.insert(it->second.begin(), it->second.end());
      });
      for (uint32_t g : by)
        for (auto& [to1, edge] : x1.senses) wakes[g].insert(to1);
    }
    std::map<uint32_t, uint8_t> state;  // 1: on the way, 2: done
    auto follow = [&](uint32_t g, auto&& self) -> void {
      if (state[g] == 1) throw Refuse{"a clock that wakes the processes that make it"};
      if (std::exchange(state[g], 1) == 2) return void(state[g] = 2);
      if (auto it = wakes.find(g); it != wakes.end())
        for (uint32_t h : it->second) self(h, self);
      state[g] = 2;
    };
    for (auto& [g, to1] : wakes) follow(g, follow);
  }

  // ---- parts ----
  // A part of its own is worth its price if it rests in enough of the cycles: what is marked and asked when it runs
  // costs about as much as kPart instructions, a branch taken the wrong way kMissed. The others are one; and all are,
  // if what they save does not pay for the turns of a component in parts (kSplit).
  static constexpr size_t kMostCode = 100000;  // instructions of one part: LLVM's time grows faster than that
  static constexpr uint32_t kMostJoined =
      12000;  // the text of the busy processes that are one part: some 50,000 instructions
  static constexpr double kPart = 50, kMissed = 80, kChosen = 1.5, kSplit = 200, kMemory = 160;
  void joinBusy(std::vector<Part>& ps, bool must) {
    std::map<uint32_t, uint32_t> into;  // group -> its busy part
    std::vector<Load> loads;
    double saved = 0;
    for (const Part& p : ps) {
      loads.push_back(loadOf(p));
      const Load& l = loads.back();
      saved += std::max(0.0, l.cost - l.share * (l.cost + kPart) - 2 - std::min(l.share, 1 - l.share) * kMissed);
    }
    const bool one = !must && saved < kSplit;
    std::vector<Part> left;
    const char* tell = std::getenv("VAMSC_DIG_STATS");
    for (size_t i = 0; i < ps.size(); ++i) {
      Part& p = ps[i];
      const Load& l = loads[i];
      const double apart = one ? HUGE_VAL : l.share * (l.cost + kPart) + 2 + std::min(l.share, 1 - l.share) * kMissed;
      if (tell && tell[0] == '4')
        std::fprintf(stderr, "  part of %u (%zu processes): cost %.0f, missed %.2f, runs in %.2f%s\n", p.cost,
                     p.procs.size(), l.cost, l.missed, l.share, l.cost <= apart ? ": busy" : "");
      if (l.cost > apart) {
        left.push_back(std::move(p));
        continue;
      }
      auto [it, isNew] = into.try_emplace(p.group, static_cast<uint32_t>(left.size()));
      if (isNew || left[it->second].cost + p.cost > kMostJoined) {
        it->second = static_cast<uint32_t>(left.size());
        left.push_back(std::move(p));
        continue;
      }
      Part& q = left[it->second];
      q.procs.insert(q.procs.end(), p.procs.begin(), p.procs.end());
      q.cost += p.cost;
    }
    ps = std::move(left);
  }
  // What a cycle costs: this program, and the same with every statement carried out and the values chosen afterwards
  // (the lanes' code with one lane: no branch to miss, but all of the text each time).
  std::pair<double, double> costs() {
    uint32_t text = 0;
    forgetNeeds();
    Part whole;
    whole.group = c.procs[0].second;
    for (auto& [pi, g] : c.procs) text += cost(d.codeOf(pi)), needProcess(pi), whole.procs.push_back(pi);
    for (uint32_t u : inputsFirst) text += unitCost(u);
    const Load one = loadOf(whole);
    double best = one.cost + kMissed * one.missed, apart = 0;
    cut();
    if (split) {
      for (const Part& p : parts)
        if (!p.procs.empty()) {
          const Load l = loadOf(p);
          apart += 2 + l.share * (l.cost + kPart + kMissed * l.missed) + std::min(l.share, 1 - l.share) * kMissed;
        }
      best = std::min(best, apart);
    }
    return {best + kMemory,
            kChosen *
                text};  // (its registers go from one cycle to the next through memory, a lane's stay in the processor)
  }
  void cut() {
    uint32_t all = 0;
    forgetNeeds();
    for (auto& [pi, g] : c.procs) all += cost(d.codeOf(pi)), needProcess(pi);
    for (uint32_t u : inputsFirst) all += unitCost(u);
    bool holds = false;
    for (uint32_t u : inputsFirst) holds = holds || d.holds(u);
    findViewed();
    holds = holds || !viewed.empty();
    const bool must = std::popcount(c.groups) > 1 || test == '4' || holds || d.settles || k.plan.wide();
    split = must || (test != '5' && (k.seen || all > kWhole));  // (after a trial run: joinBusy has the last word)
    if (!split) {
      parts.resize(1);
      parts[0].group = static_cast<uint32_t>(std::countr_zero(c.groups));
      for (auto& [pi, g] : c.procs) parts[0].procs.push_back(pi);
      return;
    }
    // The processes of one instance with one edge list; those that write one variable together.
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> at;     // (group, scope) -> part
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> owner;  // variable (a memory: for each group) -> part
    std::vector<uint32_t> root;
    auto find = [&](uint32_t i) {
      while (root[i] != i) i = root[i] = root[root[i]];
      return i;
    };
    std::vector<uint32_t> partOf(c.procs.size());
    for (uint32_t i = 0; i < c.procs.size(); ++i) {
      auto [pi, g] = c.procs[i];
      const Code& code = d.codeOf(pi);
      const uint32_t scope = k.processes[pi].second;
      auto [it, isNew] = at.try_emplace({g, scope}, static_cast<uint32_t>(root.size()));
      if (isNew) root.push_back(it->second);
      partOf[i] = it->second;
      for (const Instr& in : code.ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) {
            const uint32_t o = k.rep(l.obj);
            if (d.cls[o] != Class::State) return;
            auto [w, first1] = owner.try_emplace({o, d.memory[o] ? g : kNone32}, it->second);
            if (!first1)
              root[std::max(find(w->second), find(it->second))] = std::min(find(w->second), find(it->second));
          });
    }
    std::map<uint32_t, uint32_t> number;
    std::vector<Part> ps;
    for (uint32_t i = 0; i < c.procs.size(); ++i) {
      auto [pi, g] = c.procs[i];
      auto [it, isNew] = number.try_emplace(find(partOf[i]), static_cast<uint32_t>(ps.size()));
      if (isNew) ps.emplace_back(), ps.back().group = g, ps.back().scope = k.processes[pi].second;
      Part& p = ps[it->second];
      if (p.group != g) throw Refuse{"a variable that two clocks write"};
      p.procs.push_back(pi);
      p.cost += cost(d.codeOf(pi));
    }
    if (k.seen && test != '4' && test != '5') joinBusy(ps, must);
    if (ps.size() == 1 && !must) split = false;
    std::stable_sort(ps.begin(), ps.end(), [](const Part& p, const Part& q) { return p.group < q.group; });
    if (!split) {
      parts = std::move(ps);
      return;
    }
    for (Part& p : ps) {  // small neighbours together: a mark and a call each cost something too
      if (!parts.empty() && parts.back().group == p.group && parts.back().cost + p.cost < 30) {
        parts.back().procs.insert(parts.back().procs.end(), p.procs.begin(), p.procs.end());
        parts.back().cost += p.cost;
      } else {
        parts.push_back(std::move(p));
      }
    }
    findShared();
  }
  // Units that may keep their value and that a view reads: somebody has to evaluate them in every cycle.
  std::vector<uint32_t> viewed;
  uint32_t movedAt = 0;  // a byte: some of these have changed since the last look at them
  std::set<uint32_t>
      clocking;  // logic that is a clock: evaluated when what it reads changes, not whenever somebody looks for an edge
  void findViewed() {
    forgetNeeds();
    for (uint32_t i : c.outs)
      for (uint32_t u : d.drivers[c.refs[i].obj])
        if (c.drives(u, c.refs[i].obj, c.refs[i].elem, 0, k.objects[c.refs[i].obj].width)) needHere(u);
    for (const Clock& x1 : clocks)
      for (uint32_t u : d.drivers[x1.obj])
        if (x1.net) needHere(u), clocking.insert(u);
    if (!d.settles) clocking.clear();
    for (auto& [u, n] : c.unitN)
      if (d.sticks(u)) needHere(u);
    for (uint32_t u : inputsFirst)
      if (d.holds(u) || d.sticks(u) || clocking.count(u)) viewed.push_back(u);
  }
  // Logic that several parts read: evaluated once, if doing it for each of them costs more than once and a place in the
  // state (its value compared with what it was, stored, and those who read it marked).
  void findShared() {
    std::map<uint32_t, std::vector<uint32_t>> user;           // unit -> the parts that need it
    std::vector<std::vector<uint32_t>> direct(parts.size());  // part -> the units that its processes read themselves
    collecting = true;
    for (uint32_t i = 0; i < parts.size(); ++i) {
      forgetNeeds();
      for (uint32_t pi : parts[i].procs) {
        needProcess(pi);
        for (const Instr& in : d.codeOf(pi).ins)  // what it prints is read too (findTasks)
          for (uint32_t n = 0; in.op == SOp::SysTask && n < k.extra[in.b]; ++n)
            if (const uint32_t e = k.extra[in.b + 1 + n]; !(k.exprs[e].flags & elab::EF_StrId) && known(e))
              demand(e, [&](uint32_t u, uint32_t o, uint32_t elem) { readOut.insert(Ref{o, elem}), needHere(u); });
      }
      for (uint32_t u : inputsFirst) {
        user[u].push_back(i);
        if (std::ranges::any_of(readersOf[u], [&](const Reader& r) {
              return r.unit == kNone32 && texts[r.place.text].unit == kNone32;
            }))
          direct[i].push_back(u);
      }
    }
    collecting = false, filtered = true;
    for (uint32_t u : viewed) user.try_emplace(u);
    std::map<uint32_t, uint32_t> weight;           // of what is evaluated in place
    std::map<uint32_t, std::set<uint32_t>> below;  // the units that a unit reads
    std::set<uint32_t> kept1;
    auto lookBelow = [&](uint32_t u) -> std::set<uint32_t>& {
      auto [it, isNew] = below.try_emplace(u);
      if (!isNew) return it->second;
      auto add = [&](uint32_t v, uint32_t, uint32_t) {
        if (v != u) it->second.insert(v);
      };
      const Plan::Unit& un = k.plan.units[u];
      if (un.proc) {
        const Code& code = d.codeOf(un.id);
        for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc) demandInstr(code, code.ins[pc], add);
        if (d.listed(u))  // it looks at what it waits for, too
          for (const EventItem& i : d.itemsOf(un.id)) demand(i.expr, add);
      } else {
        demand(k.assigns[un.id].expr, add);
      }
      return it->second;
    };
    for (auto& [u, who] : user) {  // in the order of evaluation
      uint32_t n = unitCost(u);
      std::set<uint32_t>& under = lookBelow(u);
      const Plan::Unit& un = k.plan.units[u];
      for (uint32_t v : under) n += weight.count(v) ? weight[v] : 0;
      weight[u] = n = std::min(n, 1u << 20);
      bool may = false;
      if (d.sticks(u) || clocking.count(u))
        may = true;
      else if (d.holds(u))
        may = hangsOnRegisters(u);
      else if (letsGo(u))
        may = false;  // its z would count as unknown there: with what puts the drivers together
      else if (who.size() > 1)
        may = uint64_t(n) * (who.size() - 1) > 8 + 4 * std::min<size_t>(given(u).size(), 64) + who.size();
      else if (!un.proc && who.size() == 1 && n <= 12)
        may = steady(u) && border(u, parts[who[0]]);  // else a part runs whenever one of the operands changes
      if (may) kept1.insert(u), weight[u] = 1;
    }
    for (std::vector<uint32_t> todo(viewed);
         !todo.empty();) {  // what only views read is in no part: they come to it through these
      const uint32_t u = todo.back();
      todo.pop_back();
      for (uint32_t v : lookBelow(u))
        if (!below.count(v)) todo.push_back(v);
    }
    // What only one of those chosen reads is evaluated there.
    std::map<uint32_t, std::set<uint32_t>>
        evaluators;  // chosen unit -> who evaluates what reads it: units, and (from 1 << 31 on) parts
    auto spread = [&](std::vector<uint32_t> todo, uint32_t who) {
      std::set<uint32_t> seen(todo.begin(), todo.end());
      while (!todo.empty()) {
        const uint32_t u = todo.back();
        todo.pop_back();
        if (kept1.count(u)) {
          evaluators[u].insert(who);
          continue;
        }
        for (uint32_t v : below[u])
          if (seen.insert(v).second) todo.push_back(v);
      }
    };
    for (uint32_t i = 0; i < parts.size(); ++i) spread(direct[i], 1u << 31 | i);
    for (auto it = kept1.rbegin(); it != kept1.rend();) {
      const uint32_t u = *it;
      if (!d.holds(u) && !d.sticks(u) && !clocking.count(u) && user[u].size() > 1 && evaluators[u].size() == 1 &&
          *evaluators[u].begin() < 1u << 31) {
        const uint32_t reader = *evaluators[u].begin();
        it = std::make_reverse_iterator(kept1.erase(std::next(it).base()));
        spread(std::vector<uint32_t>(below[u].begin(), below[u].end()), reader);
        continue;
      }
      spread(std::vector<uint32_t>(below[u].begin(), below[u].end()), u);
      ++it;
    }
    const std::vector<uint32_t> chosen(kept1.begin(), kept1.end());
    // Single bits that hang on registers alone come first, together by the clocks of those: 64 of
    // them are a word, and most of the time it is what it was (logicFunction).
    std::map<uint32_t, uint32_t> writer;  // variable -> the groups that write it
    for (auto& [pi, g] : c.procs)
      for (const Instr& in : d.codeOf(pi).ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) { writer[k.rep(l.obj)] |= 1u << bitOf(g); });
    const std::set<uint32_t> kept(chosen.begin(), chosen.end());
    std::map<uint32_t, std::vector<uint32_t>> bits;  // by those groups
    for (uint32_t u : chosen) {
      if (k.plan.units[u].proc || d.sticks(u) || clocking.count(u)) continue;
      if (k.assigns[k.plan.units[u].id].drivers.size() != 1 ||
          k.drivers[k.assigns[k.plan.units[u].id].drivers[0]].width != 1)
        continue;
      uint32_t from = 0;
      bool alone = true;
      std::set<uint32_t> seen;
      auto look = [&](uint32_t v, auto&& self) -> void {
        if (!seen.insert(v).second) return;
        alone = alone && !k.plan.units[v].proc && (v == u || !kept.count(v));
        if (!alone) return;
        eachRead(
            k, k.assigns[k.plan.units[v].id].expr,
            [&](uint32_t o, uint32_t) { from |= writer.count(o) ? writer[o] : 0; }, [](const Expr&) {});
        demand(k.assigns[k.plan.units[v].id].expr, [&](uint32_t w, uint32_t, uint32_t) { self(w, self); });
      };
      look(u, look);
      if (alone) bits[from].push_back(u);
    }
    std::vector<Part> logic;
    std::set<uint32_t> packed;
    for (auto& [from, us] : bits)
      for (size_t i = 0; i < us.size(); ++i) {
        if (us.size() < 4) break;
        if (i % 64 == 0) logic.emplace_back(), logic.back().cost = 1u << 20;  // (nothing else joins it)
        logic.back().units.push_back(us[i]), packed.insert(us[i]);
      }
    for (uint32_t u : chosen) {
      if (packed.count(u)) continue;
      bool apart = logic.empty() || logic.back().cost > 100;
      const std::vector<uint32_t> with = logic.empty() ? std::vector<uint32_t>() : logic.back().units;
      const bool lists = d.listed(u) || std::ranges::any_of(with, [&](uint32_t v) {
                           return d.listed(v);
                         });                 // it reads what another kept, not what that would be now
      if ((d.settles || lists) && !apart) {  // in the order of the sweep: together only if none reads another, for all
                                             // are evaluated before one is stored
        const std::set<uint32_t> mine = keptBelow(u, below, kept);
        apart =
            std::ranges::any_of(with, [&](uint32_t v) { return mine.count(v) || keptBelow(v, below, kept).count(u); });
      }
      if (apart) logic.emplace_back();
      logic.back().units.push_back(u);
      logic.back().cost += unitCost(u) + 1;
    }
    numLogic = static_cast<uint32_t>(logic.size());
    parts.insert(parts.begin(), std::make_move_iterator(logic.begin()), std::make_move_iterator(logic.end()));
  }
  // The units with a place that the evaluation of u reads (itself, too, in a loop of one).
  static std::set<uint32_t> keptBelow(uint32_t u, std::map<uint32_t, std::set<uint32_t>>& below,
                                      const std::set<uint32_t>& kept) {
    std::set<uint32_t> found, seen{u};
    std::vector<uint32_t> todo{u};
    while (!todo.empty()) {
      const uint32_t v = todo.back();
      todo.pop_back();
      for (uint32_t w : below[v])
        if (kept.count(w))
          found.insert(w);
        else if (seen.insert(w).second)
          todo.push_back(w);
    }
    return found;
  }
  // A unit that may keep its value is evaluated for every value of what it reads, if that changes with the cycles
  // alone.
  bool hangsOnRegisters(uint32_t u) {
    std::set<uint32_t> seen{u};
    std::vector<uint32_t> todo{u};
    auto read = [&](uint32_t o) {
      if (d.cls[o] == Class::Ext && !d.drivers[o].empty())
        throw Refuse{"logic that may keep its value and hangs on an input"};
      if (d.cls[o] != Class::Net && d.cls[o] != Class::State)
        throw Refuse{"logic that may keep its value and hangs on an input"};
      for (uint32_t v : d.drivers[o])
        if (d.cls[o] == Class::Net && seen.insert(v).second) todo.push_back(v);
    };
    while (!todo.empty()) {
      const uint32_t v = todo.back();
      todo.pop_back();
      d.eachInput(v, read);
    }
    return true;
  }
  // One bit made of several outside the instance that reads it: `.valid(a & b[3])`.
  bool border(uint32_t u, const Part& p) const {
    const ContAssign& a = k.assigns[k.plan.units[u].id];
    if (a.scope == p.scope || a.drivers.size() != 1 || k.drivers[a.drivers[0]].width != 1) return false;
    std::set<uint32_t> objs;
    eachRead(k, a.expr, [&](uint32_t o, uint32_t) { objs.insert(o); }, [](const Expr&) {});
    return objs.size() > 1;
  }
  // The fast version always knows its value: nothing in it can be unknown when no register is.
  std::map<uint32_t, bool> steadyUnit;
  bool steady(uint32_t u) {
    auto [it, isNew] = steadyUnit.try_emplace(u, false);
    if (!isNew) return it->second;
    const Plan::Unit& un = k.plan.units[u];
    if (un.proc) return false;
    bool good = true;
    auto expr = [&](uint32_t id, auto&& self) -> void {
      const Expr& e = k.exprs[id];
      auto list = [&](uint32_t at) {
        for (uint32_t i = 0; i < k.extra[at]; ++i) self(k.extra[at + 1 + i], self);
      };
      switch (e.op) {
        case EOp::Const: good = good && !k.consts[e.a].hasUnknown(); return;
        case EOp::Read:
        case EOp::PartSel: break;
        case EOp::ReadElem: {
          uint32_t elem;
          good =
              good && !d.memory[k.rep(e.a)] && d.element(k.rep(e.a), e.b, elem) && elem < k.objects[k.rep(e.a)].count;
          break;
        }
        case EOp::BitSel:
        case EOp::IdxPartSel: {
          int64_t at;
          good = good && Design::constant(k, e.b, at) && at != INT64_MIN;
          return self(e.a, self);
        }
        case EOp::Div:
        case EOp::Mod:
        case EOp::Pow:
        case EOp::Resolve: good = false; return;
        case EOp::Concat: return list(e.a);
        case EOp::SysCall: return list(e.b);
        case EOp::Repl: return self(e.b, self);
        case EOp::Neg:
        case EOp::BitNot:
        case EOp::LogNot:
        case EOp::RedAnd:
        case EOp::RedNand:
        case EOp::RedOr:
        case EOp::RedNor:
        case EOp::RedXor:
        case EOp::RedXnor:
        case EOp::Resize: return self(e.a, self);
        case EOp::Cond: self(e.c, self); [[fallthrough]];
        default: self(e.a, self), self(e.b, self); return;
      }
      if (e.op == EOp::PartSel) {
        const int64_t lo = static_cast<int32_t>(e.b);
        good = good && lo >= 0 && lo + int64_t(e.width) <= int64_t(k.exprs[e.a].width);
        self(e.a, self);
      }
    };
    expr(k.assigns[un.id].expr, expr);
    demand(k.assigns[un.id].expr, [&](uint32_t v, uint32_t o, uint32_t) {
      uint32_t driven = 0;
      for (uint32_t x1 : d.drivers[o])
        if (!k.plan.units[x1].proc)
          for (uint32_t dr : k.assigns[k.plan.units[x1].id].drivers)
            driven += k.rep(k.drivers[dr].obj) == o ? k.drivers[dr].width : 0;
      good = good && v != u && driven == uint64_t(k.objects[o].width) * k.objects[o].count && steady(v);
    });
    return steadyUnit[u] = good;
  }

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
  std::vector<Field> views;
  uint32_t firstPlace() const { return (numLogic + 63) / 64 * 64; }  // of the processes' parts; the logic comes first
  uint32_t places1() const { return firstPlace() + static_cast<uint32_t>(parts.size()) - numLogic; }
  uint32_t actWords() const { return (places1() + 63) / 64; }
  void layout() {
    const size_t nr = c.refs.size();
    regOf.assign(nr, kNone32), memOf.assign(nr, kNone32);
    std::vector<uint32_t> partOf(nr, 0);  // per ref: who writes it
    std::vector<uint8_t> written(nr, 0);
    for (uint32_t i = 0; i < parts.size(); ++i)
      for (uint32_t pi : parts[i].procs)
        for (const Instr& in : d.codeOf(pi).ins)
          if (in.op == SOp::AssignNB || in.op == SOp::Assign)
            d.leaves(in.a, [&](const LVal& l) {
              const uint32_t o = k.rep(l.obj);
              if (d.memory[o] || d.cls[o] != Class::State) return;
              d.eachElement(l, [&](uint32_t elem) { partOf[refOf(o, elem)] = i, written[refOf(o, elem)] = 1; });
            });
    uint32_t at = 64;
    actAt = at, at += (8 * actWords() + 63) / 64 * 64;
    uint64_t end = at;
    const uint32_t base = at;
    auto place = [&](uint32_t p, bool changes) {
      if (changes) parts[p].from = at;
      for (uint32_t bytes : {64u, 8u, 4u, 2u, 1u})  // the wide ones first: all lie at multiples of their size
        for (uint32_t r = 0; r < nr; ++r) {
          const Ref& ref = c.refs[r];
          if (d.cls[ref.obj] != Class::State || ref.elem == kNone32 ||
              (changes ? !written[r] || partOf[r] != p : written[r]))
            continue;
          const uint32_t w = k.objects[ref.obj].width, size = cellBytes(w);
          if (bytes == 64 ? size <= 8 : size != bytes) continue;
          if (k.objects[ref.obj].kind == elab::ObjKind::Real) throw Refuse{"a real variable"};
          regOf[r] = static_cast<uint32_t>(regs.size());
          if (changes) parts[p].regs.push_back(regOf[r]);
          regs.push_back(Reg{r, w, at, 0});
          at += size;
        }
      if (changes) parts[p].to = at;
      at = (at + 63) / 64 * 64;
    };
    for (uint32_t p = 0; p < parts.size(); ++p) place(p, true);
    place(0, false);  // what nobody writes
    regBytes = at - base;
    regsAt = base;
    for (Reg& r : regs) {
      r.plane = r.at + regBytes;
      out.fields.push_back(Field{vd_field::Reg, r.at, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
      out.fields.push_back(Field{vd_field::Unknown, r.plane, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
    }
    end = uint64_t(base) + (split ? 2 : 4) * uint64_t(regBytes);
    auto room = [&](uint64_t bytes) {
      const uint64_t was = end;
      end = (end + bytes + 63) / 64 * 64;
      if (end > UINT32_MAX / 2) throw Refuse{"a state of more than 2 GB"};
      return static_cast<uint32_t>(was);
    };
    uint32_t wireBytes = 0;
    for (uint32_t p = 0; p < numLogic; ++p)
      for (uint32_t u : parts[p].units)
        for (const Driver& x1 : given(u)) {
          const uint32_t size = cellBytes(x1.width), align = std::min(8u, size);
          wireBytes = (wireBytes + align - 1) / align * align;
          wires[u].push_back(static_cast<uint32_t>(end) + wireBytes);
          wireBytes += size;
        }
    wirePlanes = (wireBytes + 63) / 64 * 64;
    room(2 * uint64_t(wirePlanes));
    for (auto& [u, at1] : wires) {
      if (!d.holds(u) && !d.sticks(u)) continue;
      kept[u] = at1, out.kept.insert(u);
      const std::vector<Driver> all = given(u);
      for (size_t i = 0; i < all.size(); ++i) {
        const uint32_t ref = c.refN.at(Ref{k.rep(all[i].obj), all[i].elem}), lo = static_cast<uint32_t>(all[i].lo);
        out.fields.push_back(Field{vd_field::Held, at1[i], cellBytes(all[i].width), all[i].width, lo, ref, 0, {}});
        out.fields.push_back(
            Field{vd_field::HeldX, at1[i] + wirePlanes, cellBytes(all[i].width), all[i].width, lo, ref, 0, {}});
      }
    }
    const uint32_t lasts = clocks.empty() ? 0 : room(clocks.size() + 1);
    movedAt = lasts + static_cast<uint32_t>(clocks.size());
    for (Clock& x1 : clocks) {
      x1.last = lasts + static_cast<uint32_t>(&x1 - clocks.data());
      out.fields.push_back(Field{vd_field::Last, x1.last, 1, 2, 1, c.refN.at(Ref{x1.obj, 0}), 0, {}});
    }
    for (uint32_t r = 0; r < nr; ++r) {
      const Ref& ref = c.refs[r];
      if (d.cls[ref.obj] != Class::State || ref.elem != kNone32) continue;
      const Object& o = k.objects[ref.obj];
      Mem m;
      m.ref = r, m.w = o.width, m.stride = cellBytes(o.width), m.depth = o.count;
      m.at = room(uint64_t(m.stride) * m.depth), m.plane = room(uint64_t(m.stride) * m.depth);
      memOf[r] = static_cast<uint32_t>(mems.size());
      mems.push_back(m);
      out.fields.push_back(Field{vd_field::Memory, static_cast<uint32_t>(m.at), m.stride, m.w, m.depth, r, 0, {}});
      out.fields.push_back(Field{vd_field::Unknown, static_cast<uint32_t>(m.plane), m.stride, m.w, m.depth, r, 0, {}});
    }
    // The nets of a view lie together, the widest first, and so do their unknown bits: a dump compares all of them at
    // every step.
    for (uint32_t i = 0, to = 0; i < c.outs.size(); i = to) {
      auto partOf = [&](uint32_t j) {
        return static_cast<uint32_t>(uint64_t(j) * numViews() / c.outs.size());
      };
      auto width = [&](uint32_t j) {
        return k.objects[c.refs[c.outs[j]].obj].width;
      };
      const uint32_t part = partOf(i);
      while (to < c.outs.size() && partOf(to) == part) ++to;
      std::vector<uint32_t> order(to - i), at(to - i);
      std::iota(order.begin(), order.end(), i);
      std::ranges::stable_sort(order, std::greater<>{}, [&](uint32_t j) { return cellBytes(width(j)); });
      uint32_t bytes = 0;
      for (uint32_t j : order) at[j - i] = bytes, bytes += cellBytes(width(j));
      const uint32_t values = room(bytes), planes = room(bytes);
      for (uint32_t j = i; j < to; ++j) {
        out.fields.push_back(
            Field{vd_field::Out, values + at[j - i], cellBytes(width(j)), width(j), 1, c.outs[j], part, {}});
        out.fields.push_back(
            Field{vd_field::OutX, planes + at[j - i], cellBytes(width(j)), width(j), 1, c.outs[j], part, {}});
      }
    }
    // For Kernel::enterCycles: begin afresh, with the slow version, one cycle at a time.
    for (uint32_t h : {kUnknown, kHold, kFresh}) {
      out.fields.push_back(Field{vd_field::Const, h, 8, 64, 1, kNone32, 0, {}});
      out.fields.back().row = 1;
    }
    stateEnd = end;
  }
  uint32_t numViews() const { return std::min<uint32_t>(static_cast<uint32_t>(c.outs.size()), 16); }
  uint32_t regsAt = 0;
  uint64_t stateEnd = 0;  // (logs and copies of the inputs come after it, found while the code is made)
  uint32_t more(uint32_t bytes, uint32_t align) {
    stateEnd = (stateEnd + align - 1) / align * align;
    const uint64_t was = stateEnd;
    stateEnd += bytes;
    if (stateEnd > UINT32_MAX / 2) throw Refuse{"a state of more than 2 GB"};
    return static_cast<uint32_t>(was);
  }

  // ---- marks ----
  LLVMValueRef actPtr(uint32_t w) { return bytePtr(st, actAt + 8 * uint64_t(w)); }
  void mark(const Bits& who) {
    for (uint32_t w = 0; w < who.size(); ++w)
      if (who[w]) store(Or(load(x.i64, actPtr(w)), x.ci64(who[w])), actPtr(w));
  }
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
  void findReaders() {
    regReaders.assign(regs.size(), {}), memReaders.assign(mems.size(), {}), wireReaders.clear(), inputReaders.clear();
    for (const Part& p : parts) {
      for (uint32_t r : p.reads.regs)
        setBit(p.insideRegs.count(r) ? regReaders[r].open : regReaders[r].always, p.place);
      for (uint32_t m : p.reads.mems) setBit(memReaders[m], p.place);
      for (uint32_t u : p.reads.wires)
        setBit(p.insideWires.count(u) ? wireReaders[u].open : wireReaders[u].always, p.place);
      for (uint32_t u : p.reads.inputs) setBit(inputReaders[u], p.place);
    }
    for (uint32_t m = 0; m < mems.size();
         ++m)  // who writes over another's word: that one has it to write again, the same or not
      if (memWriters[m].size() > 1)
        for (uint32_t i : memWriters[m]) setBit(memReaders[m], parts[numLogic + i].place);
  }
  // The guard of a part: of the branches of its processes (the texts of the function being made)
  // the one behind which it reads most of what others write, the deeper ones sooner.
  void findGuard(Part& p) {
    std::map<uint32_t, std::vector<Reader>> regsAt, wiresAt;
    std::set<uint32_t> fixed;  // registers that a body loads before it begins
    auto reads1 = [&](uint32_t id, Reader by) {
      eachRead(
          k, id,
          [&](uint32_t o, uint32_t elem) {
            if (d.cls[o] != Class::State || d.memory[o]) return;
            for (uint32_t i = elem == kNone32 ? 0 : elem; i < k.objects[o].count && (elem == kNone32 || i == elem); ++i)
              if (c.refN.count(Ref{o, i}) && regOf[refOf(o, i)] != kNone32) regsAt[regOf[refOf(o, i)]].push_back(by);
          },
          [](const Expr&) {});
    };
    auto target = [&](uint32_t id, Reader by, auto&& self) -> void {
      const LVal& l = k.lvals[id];
      if (l.op == LOp::Concat) {
        for (uint32_t i = 0; i < k.extra[l.a]; ++i) self(k.extra[l.a + 1 + i], by, self);
        return;
      }
      if (l.index != kNone32)
        for (uint32_t i = 0; i < k.extra[l.index]; ++i) reads1(k.extra[l.index + 1 + i], by);
      if (l.op == LOp::Bit || l.op == LOp::IdxPart) reads1(l.a, by);
    };
    for (uint32_t t = 1; t < texts.size(); ++t)
      for (uint32_t pc = 1; pc + 1 < texts[t].code->ins.size(); ++pc) {
        const Instr& in = texts[t].code->ins[pc];
        const Reader by{{t, pc}, kNone32};
        if (in.op == SOp::Assign || in.op == SOp::AssignNB) reads1(in.b, by), target(in.a, by, target);
        if (in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) {
            const uint32_t o = k.rep(l.obj);
            for (uint32_t i = 0; i < k.objects[o].count; ++i)
              if (d.cls[o] == Class::State && c.refN.count(Ref{o, i}) && regOf[refOf(o, i)] != kNone32)
                fixed.insert(regOf[refOf(o, i)]);
          });
        if (in.op == SOp::JumpIfNot) reads1(in.b, by);
        if (in.op == SOp::Case) {
          reads1(in.a, by);
          for (uint32_t i = 0; i < texts[t].code->caseTables[in.b][0]; i += 2)
            reads1(texts[t].code->caseTables[in.b][1 + i], by);
        }
      }
    for (uint32_t u : inputsFirst) {
      if (wires.count(u))
        wiresAt[u].push_back(Reader{{}, u});
      else if (!k.plan.units[u].proc)
        reads1(k.assigns[k.plan.units[u].id].expr, Reader{{}, u});
    }
    struct What {
      Place at;
      uint32_t id;
      bool wire;
      int64_t weight;  // 0: its own
    };
    std::vector<What> all;
    const std::set<uint32_t> own(p.regs.begin(), p.regs.end());
    for (auto& [r, by] : regsAt)
      if (!fixed.count(r))
        all.push_back({outermost(whereRead(by)), r, false, own.count(r) ? 0 : int64_t(cellBytes(regs[r].w))});
    for (auto& [u, by] : wiresAt) all.push_back({outermost(whereRead(by)), u, true, 2});
    std::map<Place, int64_t> gain;  // per statement that not every way through its process passes
    auto above = [&](Place at1, auto&& each) {
      Text& t = texts[at1.text];
      if (!t.code || !at1.pc) return;
      meet(t, 1, 1);
      for (uint32_t pc = at1.pc; pc && pc != kNone32; pc = t.above[pc]) each(Place{at1.text, pc});
    };
    std::map<uint32_t, std::set<uint32_t>> always;  // per text: what every way passes
    for (uint32_t t = 1; t < texts.size(); ++t)
      if (texts[t].unit == kNone32)
        above(Place{t, static_cast<uint32_t>(texts[t].code->ins.size() - 1)}, [&](Place q) { always[t].insert(q.pc); });
    for (const What& w : all)
      above(w.at, [&](Place q) {
        if (!always[q.text].count(q.pc)) gain[q] += w.weight;
      });
    double best = 0;
    for (auto& [at1, g] : gain) {
      if (g <= 0) continue;
      double depth = 0;  // conditions passed on the way: a statement above which another one can follow
      const Text& t = texts[at1.text];
      for (uint32_t pc = at1.pc; pc && pc != kNone32; pc = t.above[pc])
        if (const uint32_t up1 = t.above[pc];
            up1 && up1 != kNone32 && (t.code->ins[up1].op == SOp::JumpIfNot || t.code->ins[up1].op == SOp::Case))
          ++depth;
      const double score = double(g) * (1.0 - std::pow(0.5, depth));
      if (score > best) best = score, p.guard = at1, p.guarded = true;
    }
    if (!p.guarded) return;
    for (const What& w : all)
      above(w.at, [&](Place q) {
        if (q == p.guard) (w.wire ? p.insideWires : p.insideRegs).insert(w.id);
      });
  }
  // The turns of the parts: readers before writers, as far as that goes (the heuristic of Eades, Lin
  // and Smyth: what only reads the others first, what only is read last, else the one that gains most).
  void arrange() {
    const uint32_t n = static_cast<uint32_t>(parts.size()) - numLogic;
    for (uint32_t i = 0; i < numLogic; ++i) parts[i].place = i;
    std::vector<uint32_t> writer(regs.size(), kNone32);
    memWriters.assign(mems.size(), {});
    for (uint32_t i = 0; i < n; ++i) {
      const Part& p = parts[numLogic + i];
      for (uint32_t r : p.regs) writer[r] = i;
      for (uint32_t pi : p.procs)
        for (const Instr& in : d.codeOf(pi).ins)
          if (in.op == SOp::AssignNB || in.op == SOp::Assign)
            d.leaves(in.a, [&](const LVal& l) {
              if (const uint32_t o = k.rep(l.obj); d.memory[o]) memWriters[memOf[refOf(o, kNone32)]].insert(i);
            });
    }
    std::vector<std::map<uint32_t, int64_t>> before(n), after(n);  // reader -> writer, by the bytes read
    auto edge = [&](uint32_t reader, uint32_t w, int64_t bytes) {
      if (w != kNone32 && w != reader) before[reader][w] += bytes, after[w][reader] += bytes;
    };
    for (uint32_t i = 0; i < n; ++i) {
      for (uint32_t r : parts[numLogic + i].reads.regs) edge(i, writer[r], cellBytes(regs[r].w));
      for (uint32_t m : parts[numLogic + i].reads.mems)
        for (uint32_t w : memWriters[m]) edge(i, w, 16);
    }
    std::vector<int64_t> gain(n, 0);
    std::vector<uint32_t> in(n), outs(n);
    for (uint32_t i = 0; i < n; ++i) {
      outs[i] = static_cast<uint32_t>(before[i].size()), in[i] = static_cast<uint32_t>(after[i].size());
      for (auto& [w, b] : before[i]) gain[i] += b;
      for (auto& [r, b] : after[i]) gain[i] -= b;
    }
    std::vector<uint8_t> done(n, 0);
    std::vector<uint32_t> ready[2];  // that nobody left reads (they come first), that read nobody left (last)
    for (uint32_t i = n; i-- > 0;) {
      if (!in[i])
        ready[0].push_back(i);
      else if (!outs[i])
        ready[1].push_back(i);
    }
    std::set<std::pair<int64_t, uint32_t>> best;
    for (uint32_t i = 0; i < n; ++i) best.insert({-gain[i], i});
    uint32_t first = firstPlace(), last = first + n;
    for (uint32_t left = n; left--;) {
      uint32_t i = kNone32;
      bool front = true;
      for (int which = 0; which < 2 && i == kNone32; ++which)
        while (i == kNone32 && !ready[which].empty()) {
          const uint32_t c1 = ready[which].back();
          ready[which].pop_back();
          if (!done[c1]) i = c1, front = which == 0;
        }
      if (i == kNone32) i = best.begin()->second;
      done[i] = 1;
      best.erase({-gain[i], i});
      parts[numLogic + i].place = front ? first++ : --last;
      auto change = [&](uint32_t j, int64_t by) {
        if (done[j]) return;
        best.erase({-gain[j], j});
        gain[j] += by;
        best.insert({-gain[j], j});
      };
      for (auto& [w, b] : before[i]) {
        change(w, b);
        if (!--in[w] && !done[w]) ready[0].push_back(w);
      }
      for (auto& [r, b] : after[i]) {
        change(r, -b);
        if (!--outs[r] && !done[r]) ready[1].push_back(r);
      }
    }
    if (const uint32_t ordered =
            c.ordered()) {  // those that write one memory: in the order of their groups (the parts are in it)
      if (k.plan.wide() || std::ranges::any_of(clocks, [&](const Clock& x1) {
            return std::ranges::any_of(x1.senses, [&](const auto& s) { return ordered >> s.first & 1; });
          }))
        throw Refuse{"a memory that two clocks of the design's own write"};
      std::set<uint32_t> some;
      for (const std::set<uint32_t>& ws : memWriters)
        if (ws.size() > 1) some.insert(ws.begin(), ws.end());
      std::vector<uint32_t> turns;
      for (uint32_t i : some) turns.push_back(parts[numLogic + i].place);
      std::ranges::sort(turns);
      auto turn = turns.begin();
      for (uint32_t i : some) parts[numLogic + i].place = *turn++;
    }
    std::vector<uint32_t> latest(regs.size(), 0), memLatest(mems.size(), 0);
    for (uint32_t i = numLogic; i < parts.size(); ++i) {
      for (uint32_t r : parts[i].reads.regs) latest[r] = std::max(latest[r], parts[i].place);
      for (uint32_t m : parts[i].reads.mems) memLatest[m] = std::max(memLatest[m], parts[i].place);
    }
    for (uint32_t i = numLogic; i < parts.size(); ++i) {
      Part& p = parts[i];
      for (uint32_t r : p.regs)
        if (latest[r] > p.place) p.shadows.push_back(r);
      if (!p.shadows.empty()) p.shadowAt = more(2 * span(p), 64);
    }
    for (uint32_t m = 0; m < mems.size(); ++m)
      for (uint32_t w : memWriters[m])
        if (memWriters[m].size() > 1 || memLatest[m] > parts[numLogic + w].place) parts[numLogic + w].late.insert(m);
  }

  // ---- functions ----
  void places() {  // of the registers, for the function that has begun
    for (uint32_t r = 0; r < regs.size(); ++r) {
      cur[r] = next[r] = bytePtr(st, regs[r].at);
      if (slow) curB[r] = nextB[r] = bytePtr(st, regs[r].plane);
    }
  }
  // What part p computes; false: it met something unknown, and nothing has changed.
  LLVMValueRef partFunction(Part& p, uint32_t number, bool isSlow, bool isTrial) {
    slow = isSlow, trial = isTrial;
    mineRegs = std::set<uint32_t>(p.regs.begin(), p.regs.end());
    forgetNeeds();
    for (uint32_t pi : p.procs) needProcess(pi);
    settleNeeds();
    if (split && isTrial && isSlow) findGuard(p);
    begin(std::format("{}_{}{}", name, number, isSlow ? "_slow" : ""), x.i1, {});
    places();
    LLVMBasicBlockRef mine = block();
    to(mine);
    bail = cell(x.i1, num(1, 0));
    const bool keep = split && !isTrial;  // the final function of one part of several
    accs.clear();
    const uint32_t bytes = p.to - p.from;
    uint32_t backup = 0;
    if (keep) {
      if (!slow && p.stops[0] && bytes) copy(p.from, backup = more(bytes, 64), bytes);
      for (uint32_t r : p.shadows) {
        LLVMTypeRef t = intTy(8 * cellBytes(regs[r].w));
        auto beside = [&](LLVMValueRef from) {
          LLVMValueRef q = cell(t, nullptr), v = load(t, from);
          LLVMSetAlignment(v, std::min(8u, cellBytes(regs[r].w)));
          store(v, q);
          return q;
        };
        next[r] = beside(cur[r]);
        if (slow) nextB[r] = beside(curB[r]);
      }
      uint32_t n = 0;
      siteCells = [&, n](uint32_t mem, bool) mutable {
        if (!p.late.count(mem)) return Site{};
        if (n == p.log.size()) {
          const uint32_t w = mems[mem].w, size = cellBytes(w), align = std::min(8u, size);
          p.log.push_back({mem, more(1, 1), more(8, 8), more(size, align), more(size, align),
                           more(size, align)});  // (one version may write all its bits, the other not)
        }
        LLVMBasicBlockRef here =
            LLVMGetInsertBlock(B());  // its places are asked for at the end, too: made where everything sees them
        to(first);
        const Site s = siteOfLog(p.log[n++]);
        to(here);
        return s;
      };
      const std::set<uint32_t> waits(p.shadows.begin(), p.shadows.end());
      top = mine;
      opened = nullptr;
      if (p.guarded) {
        opened = cell(x.i1, num(1, 0));
        onPlace = [&](Place at1) {
          if (at1 == p.guard) store(num(1, 1), opened);
        };
      }
      onWrite = [&, waits](uint32_t r, V v) {
        if (!waits.count(r)) changes1(r, v, next[r], slow ? nextB[r] : nullptr);
      };
    }
    for (uint32_t pi : p.procs) {
      try {
        process(pi, nullptr);
      } catch (Refuse& r) {
        r.process = pi;
        throw;
      }
    }
    siteCells = nullptr, onWrite = nullptr, onPlace = nullptr;
    LLVMBasicBlockRef after = LLVMGetInsertBlock(B());
    to(first);
    std::vector<Site> mineSites, lateSites;
    for (const Site& s : sites) (keep && p.late.count(s.mem) ? lateSites : mineSites).push_back(s);
    for (const Site& s : mineSites) storeCell(num(1, 0), s.on, 1);
    LLVMBuildBr(B(), mine);
    to(after);
    if (stops && !slow) {
      LLVMValueRef bad = load(x.i1, bail);
      for (uint32_t r = 0; r < regs.size(); ++r)
        if (nextB[r]) bad = Or(bad, load(x.i1, nextB[r]));
      LLVMBasicBlockRef stop = block("stop"), go = block("go");
      LLVMBuildCondBr(B(), bad, stop, go);
      to(stop);
      if (backup) copy(backup, p.from, bytes);
      for (const Site& s : lateSites) storeCell(num(1, 0), s.on, 1);
      LLVMBuildRet(B(), num(1, 0));
      to(go);
    }
    for (const Site& s : mineSites)
      when(loadCell(s.on, 1), [&] {
        put(s);
        if (keep) mark(memReaders[s.mem]);
      });
    if (keep) {
      if (!p.shadows.empty() || !lateSites.empty()) {
        LLVMValueRef any1 = nullptr;
        for (const Site& s : lateSites) any1 = Or(any1, loadCell(s.on, 1));
        for (uint32_t r : p.shadows) {
          any1 = Or(any1, cmp(LLVMIntNE, loadCell(next[r], regs[r].w), loadCell(cur[r], regs[r].w)));
          if (slow) any1 = Or(any1, cmp(LLVMIntNE, loadCell(nextB[r], regs[r].w), loadCell(curB[r], regs[r].w)));
        }
        when(any1, [&] {
          for (uint32_t r : p.shadows) {
            storeCell(loadCell(next[r], regs[r].w), shadowPtr(p, r, false), regs[r].w);
            if (slow) storeCell(loadCell(nextB[r], regs[r].w), shadowPtr(p, r, true), regs[r].w);
          }
          putBit(pendAt, p, num(1, 1));
          if (slow) putBit(murkyAt, p, num(1, 1));
        });
      }
      if (p.guarded) {
        putBit(openAt, p, load(x.i1, opened));
      }
      if (slow) settleDim(p);
      markChanges();
    }
    LLVMBuildRet(B(), num(1, 1));
    if (isTrial) p.stops[isSlow] = stops, p.again[isSlow] = late;
    return finish(p);
  }
  LLVMValueRef shadowPtr(const Part& p, uint32_t r, bool plane) {
    return bytePtr(st, p.shadowAt + (regs[r].at - p.from) + (plane ? span(p) : 0));
  }
  static uint32_t span(const Part& p) { return (p.to - p.from + 63) / 64 * 64; }
  Site siteOfLog(const Part::Log& l) {
    return Site{l.mem,
                bytePtr(st, l.on),
                bytePtr(st, l.at),
                bytePtr(st, l.a),
                bytePtr(st, l.b),
                l.bits ? bytePtr(st, l.bits) : nullptr};
  }
  // A bit per part: its new values wait (they may have unknown bits); it has come to its guard; it
  // must run in its slow version.
  uint32_t maskAt = 0;  // stepFunction
  uint32_t pendAt = 0, murkyAt = 0, openAt = 0, dimAt = 0;
  LLVMValueRef bitWord(uint32_t base, const Part& p) { return bytePtr(st, base + 8 * uint64_t(p.place / 64)); }
  void putBit(uint32_t base, const Part& p, LLVMValueRef on) {
    LLVMValueRef w = bitWord(base, p), bit = x.ci64(uint64_t(1) << p.place % 64);
    store(Or(And(load(x.i64, w), LLVMConstNot(bit)), sel(on, bit, x.ci64(0))), w);
  }
  // At the end of a slow version: whether the next run has to be one, too.
  void settleDim(const Part& p) {
    LLVMValueRef some = nullptr;
    auto plane = [&](LLVMValueRef at1, uint32_t w) {
      LLVMValueRef b = loadCell(at1, w);
      b = w > 64                   ? LLVMBuildZExt(B(), nonzero(b), x.i64, "")
          : LLVMTypeOf(b) == x.i64 ? b
                                   : LLVMBuildZExt(B(), b, x.i64, "");
      some = Or(some, b);
    };
    std::set<uint32_t> mine(p.reads.regs.begin(), p.reads.regs.end());
    mine.insert(p.regs.begin(), p.regs.end());
    for (uint32_t r : mine) plane(curB[r], regs[r].w);
    for (uint32_t r : p.shadows) plane(nextB[r], regs[r].w);
    auto wire = [&](uint32_t u) {
      const std::vector<Driver> all = given(u);
      for (size_t i = 0; i < all.size(); ++i) plane(bytePtr(st, wires.at(u)[i] + wirePlanes), all[i].width);
    };
    for (uint32_t u : p.reads.wires) wire(u);
    for (uint32_t u : p.units) wire(u);
    for (uint32_t u : p.reads.inputs)
      if (LLVMValueRef i = x.ci64(~uint64_t(u)); true)
        some = Or(some, load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "")));
    putBit(dimAt, p, some ? nonzero(some) : num(1, 0));
  }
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
  std::map<Readers, LLVMValueRef> accs, dims;  // dims: ... and has an unknown bit now
  LLVMBasicBlockRef top = nullptr;  // where the function's code begins: what is written there is written every time
  void changes1(uint32_t r, V v, LLVMValueRef was, LLVMValueRef wasB) {
    if (regReaders[r].empty()) return;
    LLVMValueRef& acc = accs[regReaders[r]];
    if (!acc) acc = cell(x.i64, x.ci64(0));
    auto wide64 = [&](LLVMValueRef p) {
      return LLVMTypeOf(p) == x.i64 ? p : LLVMBuildZExt(B(), p, x.i64, "");
    };
    LLVMValueRef diff;
    if (v.w > 64 && (v.w > 128 || slow) && LLVMGetInsertBlock(B()) != top) {
      diff = x.ci64(1);  // under a condition: most likely it did
    } else {
      diff = Xor(loadCell(was, v.w), v.a);
      if (wasB) diff = Or(diff, v.b ? Xor(loadCell(wasB, v.w), v.b) : loadCell(wasB, v.w));
      diff = v.w > 64 ? LLVMBuildZExt(B(), nonzero(diff), x.i64, "") : wide64(diff);
    }
    store(Or(load(x.i64, acc), diff), acc);
    if (wasB && v.b) dim(regReaders[r], LLVMBuildZExt(B(), nonzero(v.b), x.i64, ""));
  }
  void dim(const Readers& who, LLVMValueRef some) {
    LLVMValueRef& acc = dims[who];
    if (!acc) acc = cell(x.i64, x.ci64(0));
    store(Or(load(x.i64, acc), some), acc);
  }
  void markChanges() {
    std::map<uint32_t, LLVMValueRef> words, open1;
    for (auto& [who, acc] : accs) {
      LLVMValueRef some = LLVMIsConstant(acc) ? num(1, 1) : nonzero(load(x.i64, acc));
      for (uint32_t w = 0; w < std::max(who.always.size(), who.open.size()); ++w) {
        const uint64_t a = w < who.always.size() ? who.always[w] : 0, o = w < who.open.size() ? who.open[w] : 0;
        LLVMValueRef m = x.ci64(a);
        if (o) {
          if (!open1[w]) open1[w] = load(x.i64, bytePtr(st, openAt + 8 * uint64_t(w)));
          m = Or(And(open1[w], x.ci64(o)), m);
        }
        if (a || o) words[w] = Or(words[w], sel(some, m, x.ci64(0)));
      }
    }
    for (auto& [w, v] : words) store(Or(load(x.i64, actPtr(w)), v), actPtr(w));
    for (auto& [who, acc] : dims)
      when(nonzero(load(x.i64, acc)), [&] {
        for (const Bits* bits : {&who.always, &who.open})
          for (uint32_t w = 0; w < bits->size(); ++w)
            if (LLVMValueRef q = bytePtr(st, dimAt + 8 * uint64_t(w)); (*bits)[w])
              store(Or(load(x.i64, q), x.ci64((*bits)[w])), q);
      });
    accs.clear(), dims.clear();
  }
  // The values of part p that wait go to their registers and memories.
  LLVMValueRef commitFunction(Part& p, uint32_t number, bool isSlow) {
    slow = isSlow;
    begin(std::format("{}_{}_commit{}", name, number, isSlow ? "_slow" : ""), x.voidTy, {});
    places();
    accs.clear();
    top = first;
    for (uint32_t r : p.shadows) {
      const uint32_t w = regs[r].w;
      V v{loadCell(shadowPtr(p, r, false), w), slow ? loadCell(shadowPtr(p, r, true), w) : nullptr, w};
      changes1(r, v, cur[r], slow ? curB[r] : nullptr);
      storeCell(v.a, cur[r], w);
      if (slow) storeCell(v.b, curB[r], w), storeCell(num(w, 0), shadowPtr(p, r, true), w);
    }
    for (const Part::Log& l : p.log) {
      const Site s = siteOfLog(l);
      when(loadCell(s.on, 1), [&] {
        storeCell(num(1, 0), s.on, 1);
        put(s);
        mark(memReaders[l.mem]);
      });
    }
    if (slow) putBit(murkyAt, p, num(1, 0));
    markChanges();
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline");
    if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
    out.made.push_back(f);
    return f;
  }
  LLVMValueRef finish(Part& p) {
    mineRegs.clear();
    p.reads.regs.insert(reads.regs.begin(), reads.regs.end());
    p.reads.mems.insert(reads.mems.begin(), reads.mems.end());
    p.reads.inputs.insert(reads.inputs.begin(), reads.inputs.end());
    p.reads.wires.insert(reads.wires.begin(), reads.wires.end());
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline");
    if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
    out.made.push_back(f);
    return f;
  }

  // Logic whose event control does not name all that it reads (Keep::Listed) opens when what it names has another value
  // than the last time: the state keeps that.
  struct Listed {
    uint32_t expr, at, plane;
  };
  std::map<uint32_t, std::pair<uint32_t, std::vector<Listed>>>
      shorts;  // unit -> (where the state says that it was not looked at since it began; what it names)
  const std::pair<uint32_t, std::vector<Listed>>* listed(uint32_t u) {
    if (!d.listed(u)) return nullptr;
    auto [it, isNew] = shorts.try_emplace(u);
    if (isNew) {
      it->second.first = more(8, 8);
      out.fields.push_back(Field{vd_field::Const, it->second.first, 8, 64, 1, kNone32, 0, {}});
      out.fields.back().row = 1;
      for (const EventItem& i : d.itemsOf(k.plan.units[u].id)) {
        if (std::ranges::contains(d.drivers[k.rep(k.exprs[i.expr].a)], u))
          continue;  // what it writes itself does not wake it: it is not waiting then
        const uint32_t size = cellBytes(k.exprs[i.expr].width), align = std::min(8u, size);
        const uint32_t at = more(size, align);
        it->second.second.push_back({i.expr, at, more(size, align)});
      }
    }
    return &it->second;
  }
  // Shared logic: into its places; who reads what changed is marked (they come later: other logic, or processes).
  LLVMValueRef logicFunction(Part& p, uint32_t number, bool isSlow, bool isTrial) {
    slow = isSlow, trial = true;
    const std::map<uint32_t, std::vector<uint32_t>> all = wires;
    for (uint32_t u : p.units)
      if (!d.sticks(u)) wires.erase(u);
    making.clear();
    for (uint32_t u : p.units)
      if (d.sticks(u)) making.insert(u);
    forgetNeeds();
    for (uint32_t u : p.units) needHere(u);
    settleNeeds();
    begin(std::format("{}_{}{}", name, number, isSlow ? "_slow" : ""), x.i1, {});
    places();
    bail = cell(x.i1, num(1, 0));
    accs.clear();
    const bool bits = p.cost >= 1u << 20;  // findShared: single bits
    if (bits && !p.wordAt) p.wordAt = more(8, 8);
    LLVMValueRef word = nullptr;
    evaluateHere();
    // All of it first: the fast version gives up, before it has stored anything, when a value has an unknown bit. (The
    // slow one marks who reads that value to run their slow versions, too.)
    std::map<std::pair<uint32_t, uint32_t>, V> values;  // (unit, driver)
    std::vector<std::pair<Listed, V>> named;
    std::vector<uint32_t> begun;
    for (uint32_t u : p.units) {
      unit(u);
      const std::vector<Driver> driven = given(u);
      for (uint32_t i = 0; i < driven.size(); ++i)
        for (const Seg& s : nets[Ref{k.rep(driven[i].obj), driven[i].elem}])
          if (s.lo == static_cast<uint32_t>(driven[i].lo) && s.v.w == driven[i].width)
            values[{u, i}] = slow ? s.v : decided(plain(s.v));
      if (const auto* list = listed(u)) {
        LLVMValueRef open = nullptr;
        for (const Listed& l : list->second) {
          const uint32_t w = k.exprs[l.expr].width;
          V v = slow ? ex(l.expr) : decided(plain(ex(l.expr)));
          if (slow && !v.b) v.b = num(w, 0);
          open = Or(open, Or(cmp(LLVMIntNE, loadCell(bytePtr(st, l.at), w), v.a),
                             slow ? cmp(LLVMIntNE, loadCell(bytePtr(st, l.plane), w), v.b)
                                  : nonzero(loadCell(bytePtr(st, l.plane), w))));
          named.emplace_back(l, v);
        }
        open = And(open, cmp(LLVMIntEQ, load(x.i64, bytePtr(st, list->first)), x.ci64(0)));
        begun.push_back(list->first);
        for (uint32_t i = 0; i < driven.size(); ++i) {
          V& v = values.at({u, i});
          LLVMValueRef q = bytePtr(st, all.at(u)[i]), plane = loadCell(bytePtr(st, all.at(u)[i] + wirePlanes), v.w);
          if (!slow) giveUp(And(Not(open, 1), nonzero(plane)));
          v = V{sel(open, v.a, loadCell(q, v.w)), slow ? sel(open, v.b ? v.b : num(v.w, 0), plane) : nullptr, v.w};
        }
      }
    }
    if (!slow && stops) {
      LLVMBasicBlockRef stop = block("stop"), go = block("go");
      LLVMBuildCondBr(B(), load(x.i1, bail), stop, go);
      to(stop);
      LLVMBuildRet(B(), num(1, 0));
      to(go);
    }
    for (auto& [l, v] : named)
      storeCell(v.a, bytePtr(st, l.at), v.w), storeCell(slow ? v.b : num(v.w, 0), bytePtr(st, l.plane), v.w);
    for (uint32_t at1 : begun) store(x.ci64(0), bytePtr(st, at1));
    for (uint32_t at1 = 0; at1 < p.units.size(); ++at1) {
      const uint32_t u = p.units[at1];
      const std::vector<Driver> driven = given(u);
      LLVMValueRef changed = nullptr;
      if (bits) {
        const V v = values.at({u, 0});
        word = Or(word, up(LLVMBuildZExt(B(), v.a, x.i64, ""), at1));
        if (!slow) continue;
      }
      for (size_t i = 0; i < driven.size(); ++i) {
        const Driver& r = driven[i];
        const V& v = values.at({u, static_cast<uint32_t>(i)});
        LLVMValueRef q = bytePtr(st, all.at(u)[i]);
        changed = Or(changed, cmp(LLVMIntNE, loadCell(q, r.width), v.a));
        storeCell(v.a, q, r.width);
        if (!slow) continue;
        q = bytePtr(st, all.at(u)[i] + wirePlanes);
        LLVMValueRef b = v.b ? v.b : num(r.width, 0);
        changed = Or(changed, cmp(LLVMIntNE, loadCell(q, r.width), b));
        storeCell(b, q, r.width);
        if (!isTrial) dim(wireReaders[u], LLVMBuildZExt(B(), nonzero(b), x.i64, ""));
      }
      if (isTrial || !changed) continue;
      if (clocking.count(u)) {
        LLVMValueRef q = bytePtr(st, movedAt);
        store(Or(load(x.i8, q), LLVMBuildZExt(B(), changed, x.i8, "")), q);
      }
      LLVMValueRef& acc = accs[wireReaders[u]];
      if (!acc) acc = cell(x.i64, x.ci64(0));
      store(Or(load(x.i64, acc), LLVMBuildZExt(B(), changed, x.i64, "")), acc);
    }
    if (bits) {
      LLVMValueRef was = load(x.i64, bytePtr(st, p.wordAt)), diff = Xor(was, word);
      if (slow)
        store(word, bytePtr(st, p.wordAt));
      else
        when(nonzero(diff), [&] {
          store(word, bytePtr(st, p.wordAt));
          for (size_t i = 0; i < p.units.size(); ++i)
            when(LLVMBuildTrunc(B(), down(diff, static_cast<uint32_t>(i)), x.i1, ""), [&] {
              storeCell(LLVMBuildTrunc(B(), down(word, static_cast<uint32_t>(i)), x.i1, ""),
                        bytePtr(st, all.at(p.units[i])[0]), 1);
              if (isTrial) return;
              accs[wireReaders[p.units[i]]] = x.ci64(1);
              markChanges();
            });
        });
    }
    wires = all;
    making.clear();
    for (uint32_t u : reads.wires)
      if (!d.settles && std::none_of(parts.begin(), parts.begin() + number, [&](const Part& q) {
            return std::find(q.units.begin(), q.units.end(), u) != q.units.end();
          }))
        throw Refuse{"shared logic in a loop", kNone32, true};
    if (slow && !isTrial) settleDim(p);
    markChanges();
    LLVMBuildRet(B(), num(1, 1));
    return finish(p);
  }

  void copy(uint32_t from, uint32_t to1, uint32_t bytes) {
    LLVMBuildMemCpy(B(), bytePtr(st, to1), 64, bytePtr(st, from), 64, x.ci64(bytes));
  }
  void whole(LLVMValueRef f, std::vector<LLVMValueRef> more1,
             LLVMValueRef* result = nullptr) {  // a call of one of these functions
    more1.insert(more1.begin(), {st, uni});
    LLVMValueRef r =
        LLVMBuildCall2(B(), LLVMGlobalGetValueType(f), f, more1.data(), static_cast<unsigned>(more1.size()), "");
    if (result) *result = r;
  }
  LLVMValueRef call(LLVMValueRef f, std::vector<LLVMValueRef> args = {}) {
    LLVMValueRef r;
    whole(f, std::move(args), &r);
    return r;
  }
  // The system tasks of a process of part p.
  std::map<size_t, uint32_t> flatPc;  // per task: its statement in the code with the loops written out
  void findTasks(Part& p, uint32_t pi) {
    const Code &flat = d.codeOf(pi), &code = k.codes[k.processes[pi].first];
    std::vector<FlowKernel::Say> all;
    std::vector<uint32_t> pcs;
    bool each = true;
    for (uint32_t pc = 1; pc + 1 < flat.ins.size() && each; ++pc) {
      const Instr& in = flat.ins[pc];
      if (in.op != SOp::SysTask) continue;
      FlowKernel::Say s{pi, 0, 0, {}};
      while (s.pc < code.ins.size() &&
             !(code.ins[s.pc].op == SOp::SysTask && code.ins[s.pc].b == in.b && code.ins[s.pc].node == in.node))
        ++s.pc;
      const auto id = static_cast<Sys>(in.a);
      const bool later = (id >= Sys::Strobe && id <= Sys::Strobeh) ||
                         (id >= Sys::Fstrobe && id <= Sys::Fstrobeh);  // it reads them at the end of the step
      const bool writes = (id >= Sys::Display && id <= Sys::Writeh) || (id >= Sys::Fdisplay && id <= Sys::Fwriteh);
      each = s.pc < code.ins.size() && std::none_of(flat.ins.begin() + 1, flat.ins.end() - 1, [&](const Instr& j) {
               return j.op == SOp::Jump && j.a < static_cast<uint32_t>(&j - flat.ins.data());
             });
      for (uint32_t i = 0; i < k.extra[in.b] && each && !later; ++i) {
        const uint32_t e = k.extra[in.b + 1 + i];
        std::vector<uint32_t> objs;
        k.collectReads(e, objs);
        if (objs.empty()) continue;
        each = writes && !(k.exprs[e].flags & elab::EF_StrId) && known(e);
        s.args.push_back({e, 0, 0, k.exprs[e].width});
      }
      all.push_back(std::move(s)), pcs.push_back(pc);
    }
    if (all.empty()) return;
    if (!each && std::getenv("VAMSC_DIG_STATS"))
      std::fprintf(stderr, "vamsc digital: process %u: the interpreter finds the values of its system tasks\n", pi);
    p.says.push_back(pi);
    if (!each || all.size() > 256) all.assign(1, FlowKernel::Say{pi, 0, kNone32, {}}), pcs.assign(1, 0);
    for (size_t i = 0; i < all.size(); ++i) {
      all[i].on = more(1, 1);
      for (auto& a : all[i].args) {
        const uint32_t size = cellBytes(a[3]);
        a[1] = more(size, std::min(8u, size)), a[2] = more(size, std::min(8u, size));
      }
      p.tasks.push_back(out.says.size()), flatPc[out.says.size()] = pcs[i];
      out.says.push_back(std::move(all[i]));
    }
  }
  // Whether this component can evaluate an expression that is not among those of its processes.
  bool known(uint32_t id) const {
    auto can = [&](uint32_t e1, auto&& self) -> bool {
      const Expr& e = k.exprs[e1];
      if (e.isReal() || e.width < 1 || e.width > 4096) return false;
      auto index = [&](uint32_t i) {
        return k.exprs[i].width <= 64 && self(i, self);
      };
      auto list = [&](uint32_t at, bool ix) {
        for (uint32_t i = 0; i < k.extra[at]; ++i)
          if (!(ix ? index(k.extra[at + 1 + i]) : self(k.extra[at + 1 + i], self))) return false;
        return true;
      };
      switch (e.op) {
        case EOp::Const: return true;
        case EOp::Read:
          return k.objects[k.rep(e.a)].width == e.width && k.objects[k.rep(e.a)].kind != elab::ObjKind::Real &&
                 !k.objects[k.rep(e.a)].isAuto;
        case EOp::ReadElem: {
          const uint32_t o = k.rep(e.a);
          uint32_t elem;
          if (d.cls[o] == Class::Ext && !d.memory[o] && !d.element(o, e.b, elem)) return false;
          return k.objects[o].width == e.width && k.objects[o].kind != elab::ObjKind::Real && !k.objects[o].isAuto &&
                 list(e.b, true);
        }
        case EOp::PartSel:
        case EOp::Neg:
        case EOp::BitNot:
        case EOp::LogNot:
        case EOp::RedAnd:
        case EOp::RedNand:
        case EOp::RedOr:
        case EOp::RedNor:
        case EOp::RedXor:
        case EOp::RedXnor:
        case EOp::Resize: return self(e.a, self);
        case EOp::BitSel: return self(e.a, self) && index(e.b);
        case EOp::IdxPartSel: return e.width <= k.exprs[e.a].width && self(e.a, self) && index(e.b);
        case EOp::Concat: return list(e.a, false);
        case EOp::Repl: return self(e.b, self);
        case EOp::SysCall:
          return !(e.a & kUserSys) &&
                 (static_cast<Sys>(e.a) == Sys::Signed || static_cast<Sys>(e.a) == Sys::Unsigned ||
                  static_cast<Sys>(e.a) == Sys::Clog2) &&
                 k.extra[e.b] == 1 && self(k.extra[e.b + 1], self);
        case EOp::Cond: return self(e.a, self) && self(e.b, self) && self(e.c, self);
        case EOp::Lt:
        case EOp::Le:
        case EOp::Gt:
        case EOp::Ge:
        case EOp::Eq:
        case EOp::Ne:
        case EOp::CaseEq:
        case EOp::CaseNe:
          return e.c != 2 && k.exprs[e.a].width == k.exprs[e.b].width && self(e.a, self) && self(e.b, self);
        case EOp::Div:
        case EOp::Mod: return e.width <= 128 && self(e.a, self) && self(e.b, self);
        case EOp::Add:
        case EOp::Sub:
        case EOp::Mul:
        case EOp::BitAnd:
        case EOp::BitOr:
        case EOp::BitXor:
        case EOp::BitXnor:
        case EOp::LogAnd:
        case EOp::LogOr:
        case EOp::Pow:
        case EOp::Shl:
        case EOp::Shr:
        case EOp::AShl:
        case EOp::AShr: return self(e.a, self) && self(e.b, self);
        default: return false;
      }
    };
    if (!can(id, can)) return false;
    Shape cone(d, {});
    try {
      cone.expr(id);
    } catch (const Refuse&) {
      return false;
    }
    for (const Ref& r : cone.refs)
      if (d.cls[r.obj] == Class::Net ? false : d.cls[r.obj] != Class::Ext && !c.refN.count(r)) return false;
    for (auto& [u, n] : cone.unitN)
      if (d.holds(u) || (k.plan.units[u].proc && !c.unitN.count(u))) return false;
    return true;
  }
  // Whether the processes of part p that have system tasks come to one in this cycle, a byte each (`out.says`). False:
  // the fast version met something unknown on the way.
  LLVMValueRef askFunction(Part& p, uint32_t number, bool isSlow) {
    slow = isSlow, trial = true;
    std::map<uint32_t, std::map<uint32_t, FlowKernel::Say*>> of;
    for (size_t i : p.tasks) of[out.says[i].process][flatPc.at(i)] = &out.says[i];
    forgetNeeds();
    for (uint32_t pi : p.says) asked = &of.at(pi), needProcess(pi);
    asked = nullptr;
    settleNeeds();
    begin(std::format("{}_{}_ask{}", name, number, isSlow ? "_slow" : ""), x.i1, {});
    slow = true;
    places();  // of the unknown bits, too
    slow = isSlow;
    bail = cell(x.i1, num(1, 0));
    checked = split && !slow;  // the arguments may be of registers that the part itself does not read: it is not told
                               // when these have unknown bits
    for (size_t i : p.tasks) storeCell(num(1, 0), bytePtr(st, out.says[i].on), 1);
    for (uint32_t pi : p.says) {
      asked = &of.at(pi);
      process(pi, nullptr);
      asked = nullptr;
    }
    checked = false;
    LLVMBuildRet(B(), slow || !stops ? num(1, 1) : Not(load(x.i1, bail), 1));
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline");
    if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
    out.made.push_back(f);
    return f;
  }
  // vd_component::check: 2 when the next cycle of the groups `fired` comes to a system task, else 1. Nothing of the
  // state changes but what is made from the inputs and the registers anyway. A part that is not marked comes to what it
  // came to the last time.
  LLVMValueRef checkFunction(LLVMValueRef wake, LLVMValueRef logic) {
    begin(name + "_check", x.i64, {x.i64, x.i64, x.i32});
    LLVMValueRef fired = LLVMGetParam(fn, 4), some = cell(x.i8, LLVMConstNull(x.i8));
    if (wake) call(wake);
    if (logic) call(logic, {fired});
    for (const Part& p : parts) {
      if (p.says.empty()) continue;
      auto any1 = [&] {
        LLVMValueRef v = nullptr;
        for (size_t i : p.tasks) v = Or(v, load(x.i8, bytePtr(st, out.says[i].on)));
        return v;
      };
      LLVMValueRef mine = LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(bitOf(p.group)), ""), x.i1, "");
      if (beyond(p.group))
        mine = And(mine, nonzero(And(load(x.i64, wokenPtr(p.group)), x.ci64(uint64_t(1) << (p.group - 31) % 64))));
      when(mine, [&] {
        LLVMValueRef dim1 = nullptr, look = num(1, 1);
        if (split) {
          auto bitOf = [&](uint32_t base) {
            return nonzero(
                And(load(x.i64, bytePtr(st, base + 8 * uint64_t(p.place / 64))), x.ci64(uint64_t(1) << p.place % 64)));
          };
          look = Or(bitOf(actAt), nonzero(any1()));
          dim1 = bitOf(dimAt);
        } else {
          dim1 = nonzero(Or(Or(load(x.i64, bytePtr(st, kUnknown)), load(x.i64, bytePtr(st, kLeft))),
                            load(x.i64, bytePtr(st, kInputs))));
        }
        if (test == '3') dim1 = num(1, 1);
        when(look, [&] {
          LLVMBasicBlockRef quick = block("quick"), full1 = block("full"), done = block("done");
          LLVMBuildCondBr(B(), dim1, full1, quick);
          to(quick);
          LLVMBuildCondBr(B(), call(p.ask[0]), done, full1);
          to(full1);
          call(p.ask[1]);
          LLVMBuildBr(B(), done);
          to(done);
          store(Or(load(x.i8, some), any1()), some);
        });
      });
    }
    LLVMBuildRet(B(), sel(nonzero(load(x.i8, some)), x.ci64(2), x.ci64(1)));
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }

  // Every part has to run, and nothing waits.
  LLVMValueRef undoFunction() {
    begin(name + "_undo", x.voidTy, {});
    for (const Part& p : parts)
      for (const Part::Log& l : p.log) storeCell(num(1, 0), bytePtr(st, l.on), 1);
    for (const Part& p : parts)
      if (!p.shadows.empty())
        LLVMBuildMemSet(B(), bytePtr(st, p.shadowAt + span(p)), LLVMConstInt(x.i8, 0, 0), x.ci64(span(p)), 64);
    std::vector<uint64_t> all(actWords(), 0);
    for (const Part& p : parts) all[p.place / 64] |= uint64_t(1) << p.place % 64;
    for (uint32_t w = 0; w < actWords(); ++w)
      store(x.ci64(all[w]), actPtr(w)), store(x.ci64(0), bytePtr(st, pendAt + 8 * uint64_t(w))),
          store(x.ci64(all[w]), bytePtr(st, openAt + 8 * uint64_t(w))),
          store(x.ci64(all[w]), bytePtr(st, dimAt + 8 * uint64_t(w))),
          store(x.ci64(0), bytePtr(st, murkyAt + 8 * uint64_t(w)));
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline"), x.attr(f, LLVMAttributeFunctionIndex, "cold");
    out.made.push_back(f);
    return f;
  }
  LLVMValueRef tableOf(const char* suffix, auto&& of) {  // a function per place
    std::vector<LLVMValueRef> fs(actWords() * size_t(64), LLVMConstNull(x.ptr));
    for (const Part& p : parts)
      if (LLVMValueRef f = of(p)) fs[p.place] = f;
    return x.privateConstant(LLVMConstArray2(x.ptr, fs.data(), fs.size()), (name + suffix).c_str());
  }
  // One cycle of the groups `fired`. `logicOnly`: only the shared logic that is marked.
  LLVMValueRef stepFunction(bool logicOnly) {
    LLVMValueRef fast = tableOf("_fast", [](const Part& p) { return p.fast; }),
                 other = tableOf("_slow", [](const Part& p) { return p.slow; });
    LLVMValueRef commits = tableOf("_commit", [](const Part& p) { return p.commit[0]; }),
                 commitsSlow = tableOf("_commit_slow", [](const Part& p) { return p.commit[1]; });
    const bool some = std::any_of(parts.begin(), parts.end(), [](const Part& p) { return p.commit[0]; });
    std::vector<uint32_t> groups;
    for (const Part& p : parts)
      if (p.group != kNone32 && std::find(groups.begin(), groups.end(), p.group) == groups.end())
        groups.push_back(p.group);
    begin(name + (logicOnly ? "_logic" : "_step"), x.voidTy, {x.i32});
    LLVMValueRef fired = LLVMGetParam(fn, 2);
    LLVMTypeRef partTy = LLVMFunctionType(x.i1, std::array<LLVMTypeRef, 2>{x.ptr, x.ptr}.data(), 2, 0),
                commitTy = LLVMFunctionType(x.voidTy, std::array<LLVMTypeRef, 2>{x.ptr, x.ptr}.data(), 2, 0);
    auto entry = [&](LLVMValueRef t, LLVMValueRef i) {
      return load(x.ptr, LLVMBuildInBoundsGEP2(B(), x.ptr, t, &i, 1, ""));
    };
    // Whether bit i of the words at `base` is set.
    auto bitOf = [&](uint32_t base, LLVMValueRef i) {
      LLVMValueRef w = down(i, 6), word = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, bytePtr(st, base), &w, 1, ""));
      return LLVMBuildTrunc(B(), LLVMBuildLShr(B(), word, And(i, x.ci64(63)), ""), x.i1, "");
    };
    auto run1 = [&](LLVMValueRef i) {
      LLVMValueRef args[] = {st, uni}, by = test == '3' ? other : sel(bitOf(dimAt, i), other, fast),
                   ok = LLVMBuildCall2(B(), partTy, entry(by, i), args, 2, "");
      LLVMBasicBlockRef stop = block("stop"), done = block("done");
      LLVMBuildCondBr(B(), ok, done, stop);
      to(stop);
      LLVMBuildCall2(B(), partTy, entry(other, i), args, 2, "");
      LLVMBuildBr(B(), done);
      to(done);
    };
    LLVMTypeRef one[] = {x.i64};
    LLVMValueRef cttz = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.cttz", 9), one, 1);
    auto lowest = [&](LLVMValueRef m) {
      LLVMTypeRef ps[] = {x.i64, x.i1};
      LLVMValueRef args[] = {m, num(1, 1)};
      return LLVMBuildCall2(B(), LLVMFunctionType(x.i64, ps, 2, 0), cttz, args, 2, "");
    };
    auto less = [&](LLVMValueRef m) {
      return And(m, LLVMBuildSub(B(), m, x.ci64(1), ""));
    };  // without its lowest bit
    if (d.settles) settleLogic(run1, lowest);
    for (uint32_t w = 0; w < (numLogic + 63) / 64 && !d.settles; ++w) {  // the logic: what one marks comes after it
      LLVMBasicBlockRef look = block("logic"), go = block("go"), done = block("done");
      LLVMBuildBr(B(), look);
      to(look);
      LLVMValueRef m = load(x.i64, actPtr(w));
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, m, x.ci64(0)), go, done);
      to(go);
      store(less(m), actPtr(w));
      run1(LLVMBuildAdd(B(), lowest(m), x.ci64(64 * uint64_t(w)), ""));
      LLVMBuildBr(B(), look);
      to(done);
    }
    if (logicOnly) {
      LLVMBuildRetVoid(B());
      LLVMValueRef f = end();
      out.made.push_back(f);
      return f;
    }
    // The processes' parts, a word of marks after the other: those of the groups that fired.
    const uint32_t from = firstPlace() / 64, n = actWords() - from;
    std::vector<LLVMValueRef> rows;
    std::map<uint32_t, uint32_t> rowOf;
    for (uint32_t g : groups) {
      std::vector<uint64_t> bits(n, 0);
      for (const Part& p : parts)
        if (p.group == g) bits[p.place / 64 - from] |= uint64_t(1) << p.place % 64;
      rowOf[g] = static_cast<uint32_t>(rows.size() / n);
      for (uint64_t b : bits) rows.push_back(x.ci64(b));
    }
    LLVMValueRef masks =
        groups.size() > 1 || k.plan.wide()
            ? x.privateConstant(LLVMConstArray2(x.i64, rows.data(), rows.size()), (name + "_groups").c_str())
            : nullptr;
    // The groups beyond the bits of `fired`: their rows, put together in the state.
    std::vector<uint32_t> few;
    for (uint32_t g : groups)
      if (!beyond(g)) few.push_back(g);
    if (few.size() < groups.size()) {
      if (!maskAt) maskAt = more(8 * n, 64);
      std::vector<LLVMValueRef> rowsOf;
      for (uint32_t g = 31; g < k.plan.groups.size(); ++g)
        for (uint32_t w = 0; w < n; ++w) rowsOf.push_back(rowOf.count(g) ? rows[size_t(rowOf[g]) * n + w] : x.ci64(0));
      LLVMValueRef table =
          x.privateConstant(LLVMConstArray2(x.i64, rowsOf.data(), rowsOf.size()), (name + "_others").c_str());
      for (uint32_t w = 0; w < n; ++w) store(x.ci64(0), bytePtr(st, maskAt + 8 * uint64_t(w)));
      when(nonzero(And(fired, x.ci32(1u << 31))), [&] {
        for (uint32_t g = 31; g < k.plan.groups.size(); g += 64) {
          LLVMValueRef left = cell(x.i64, nullptr);
          store(load(x.i64, wokenPtr(g)), left);
          store(x.ci64(0), wokenPtr(g));
          LLVMBasicBlockRef look = block("other"), go = block(), over = block();
          LLVMBuildBr(B(), look);
          to(look);
          LLVMValueRef m = load(x.i64, left);
          LLVMBuildCondBr(B(), nonzero(m), go, over);
          to(go);
          store(less(m), left);
          LLVMValueRef row = LLVMBuildMul(B(), LLVMBuildAdd(B(), lowest(m), x.ci64(g - 31), ""), x.ci64(n), "");
          for (uint32_t w = 0; w < n; ++w) {
            LLVMValueRef j = LLVMBuildAdd(B(), row, x.ci64(w), ""), q = bytePtr(st, maskAt + 8 * uint64_t(w));
            store(Or(load(x.i64, q), load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, table, &j, 1, ""))), q);
          }
          LLVMBuildBr(B(), look);
          to(over);
        }
      });
    }
    std::vector<LLVMValueRef> on;
    for (uint32_t g : few) on.push_back(LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(g), ""), x.i1, ""));
    auto each = [&](uint32_t base, bool grouped,
                    auto&& body1) {  // body1(place) for every bit of the words at `base`, which are cleared
      LLVMValueRef wp = cell(x.i64, nullptr), mp = cell(x.i64, nullptr);
      store(x.ci64(0), wp);
      LLVMBasicBlockRef head = block("word"), bit = block("bit"), nextWord = block("next"), done = block("over");
      LLVMBuildBr(B(), head);
      to(head);
      LLVMValueRef w = load(x.i64, wp),
                   at1 = LLVMBuildInBoundsGEP2(B(), x.i64, bytePtr(st, base + 8 * uint64_t(from)), &w, 1, ""),
                   all = load(x.i64, at1), m = all;
      if (grouped && masks) {
        LLVMValueRef mask = nullptr;
        if (few.size() < groups.size())
          mask = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, bytePtr(st, maskAt), &w, 1, ""));
        for (size_t i = 0; i < few.size(); ++i) {
          LLVMValueRef j = LLVMBuildAdd(B(), w, x.ci64(uint64_t(rowOf[few[i]]) * n), "");
          mask = Or(mask, sel(on[i], load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, masks, &j, 1, "")), x.ci64(0)));
        }
        m = And(all, mask);
      }
      store(Xor(all, m), at1);
      store(m, mp);
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, m, x.ci64(0)), bit, nextWord);
      to(bit);
      LLVMValueRef m1 = load(x.i64, mp), w1 = load(x.i64, wp);
      LLVMValueRef rest = less(m1);
      store(rest, mp);
      body1(LLVMBuildAdd(B(), LLVMBuildAdd(B(), lowest(m1), up(w1, 6), ""), x.ci64(firstPlace()), ""));
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, rest, x.ci64(0)), bit, nextWord);
      to(nextWord);
      LLVMValueRef w2 = LLVMBuildAdd(B(), load(x.i64, wp), x.ci64(1), "");
      store(w2, wp);
      LLVMBuildCondBr(B(), cmp(LLVMIntULT, w2, x.ci64(n)), head, done);
      to(done);
    };
    each(actAt, true, run1);
    if (some)
      each(pendAt, false, [&](LLVMValueRef i) {
        LLVMValueRef args[] = {st, uni};
        LLVMBuildCall2(B(), commitTy, entry(sel(bitOf(murkyAt, i), commitsSlow, commits), i), args, 2, "");
      });
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline");
    out.made.push_back(f);
    return f;
  }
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
    LLVMBuildUnreachable(B());
    to(over);
  }
  void lookForUnknown() {  // is anything left that the fast version could not hold?
    LLVMValueRef i0 = cell(x.i64, x.ci64(0)), u = cell(x.i64, nullptr);
    store(load(x.i64, bytePtr(st, kInputs)), u);
    LLVMBasicBlockRef loop = block(), done = block();
    LLVMBuildBr(B(), loop);
    to(loop);
    LLVMValueRef i = load(x.i64, i0), p = bytePtr(st, regsAt + regBytes);
    store(Or(load(x.i64, u), load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, p, &i, 1, ""))), u);
    LLVMValueRef n = LLVMBuildAdd(B(), i, x.ci64(1), "");
    store(n, i0);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n, x.ci64(regBytes / 8)), loop, done);
    to(done);
    store(load(x.i64, u), bytePtr(st, kUnknown));
    if (wires.empty()) return;  // else: when no register has an unknown bit, that logic has none either
    LLVMBasicBlockRef clear = block(), after = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntEQ, load(x.i64, u), x.ci64(0)), clear, after);
    to(clear);
    uint32_t from = UINT32_MAX;
    for (auto& [unit1, at] : wires) from = std::min(from, *std::min_element(at.begin(), at.end()));
    LLVMBuildMemSet(B(), bytePtr(st, uint64_t(from) + wirePlanes), LLVMConstInt(x.i8, 0, 0), x.ci64(wirePlanes), 64);
    LLVMBuildBr(B(), after);
    to(after);
  }
  // One cycle of a component in one piece, by one version or the other.
  LLVMValueRef tickFunction(LLVMValueRef fast, LLVMValueRef other) {
    begin(name + "_tick", x.voidTy, {x.i32});
    auto head = [&](uint32_t h) {
      return bytePtr(st, h);
    };
    LLVMBasicBlockRef quick = block("quick"), stop = block("stop"), by = block("by"), done = block("done");
    LLVMValueRef now = LLVMBuildAdd(B(), load(x.i64, head(kTicks)), x.ci64(1), "");
    store(now, head(kTicks));
    LLVMBuildCondBr(
        B(),
        test == '3'
            ? num(1, 0)
            : cmp(LLVMIntEQ, Or(Or(load(x.i64, head(kUnknown)), load(x.i64, head(kLeft))), load(x.i64, head(kInputs))),
                  x.ci64(0)),
        quick, by);
    to(quick);
    // The copy is made here: beside the cycle's code LLVM would take the registers out of the vectors.
    if (fastStops) copy(regsAt, regsAt + 2 * regBytes, regBytes);
    LLVMBuildCondBr(B(), call(fast), done, stop);
    to(stop);
    if (fastStops) copy(regsAt + 2 * regBytes, regsAt, regBytes);
    LLVMValueRef hold = load(x.i64, head(kHold)), twice = up(hold, 1),
                 ran = LLVMBuildSub(B(), now, load(x.i64, head(kStopped)), "");
    twice = sel(cmp(LLVMIntULT, twice, x.ci64(1024)), twice, x.ci64(1024));
    hold = sel(cmp(LLVMIntULT, ran, up(hold, 2)), twice, x.ci64(1));
    store(hold, head(kHold)), store(hold, head(kLeft)), store(now, head(kStopped));
    LLVMBuildBr(B(), by);
    to(by);
    LLVMValueRef left = load(x.i64, head(kLeft));
    store(sel(cmp(LLVMIntEQ, left, x.ci64(0)), left, LLVMBuildSub(B(), left, x.ci64(1), "")), head(kLeft));
    call(other);
    LLVMBuildBr(B(), done);
    to(done);
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  bool fastStops = false;
  // Which groups the design's own clocks wake: what they are against what they were. `which`: 1 the
  // registers, 2 the logic, 3 both.
  // Of a design with latches or loops: first all the shared logic, which is right from then on.
  LLVMValueRef edgesFunction(LLVMValueRef wake, LLVMValueRef logic) {
    slow = true, trial = true;
    forgetNeeds();
    std::map<uint32_t, std::vector<uint32_t>> none;
    if (!d.settles) std::swap(none, wires);  // everything from the registers: the shared logic may be behind
    for (const Clock& x1 : clocks)
      for (uint32_t u : d.drivers[x1.obj])
        if (x1.net) needHere(u);
    settleNeeds();
    begin(name + "_edges", x.i64, {x.i64, x.i64, x.i32});
    if (d.settles)  // (1 alone: something it reads may still change in this time step, and a latch must not see the
                    // state between)
      when(nonzero(And(LLVMGetParam(fn, 3), x.ci64(2))), [&] {
        call(wake);
        if (logic) call(logic, {x.ci32(0)});
      });
    places();
    LLVMValueRef which = LLVMGetParam(fn, 3), mask = cell(x.i32, x.ci32(0));
    Body mine;
    mine.where = InNet;
    // Those that shared logic makes (Flow::clocking) come last, and are looked at only if one of them has changed.
    std::vector<Clock> turn(clocks);
    const auto quiet = std::stable_partition(turn.begin(), turn.end(), [&](const Clock& x1) {
      return !d.settles || !x1.net ||
             !std::ranges::all_of(d.drivers[x1.obj], [&](uint32_t u) { return clocking.count(u); });
    });
    LLVMBasicBlockRef end1 = nullptr;
    for (auto at1 = turn.begin(); at1 != turn.end(); ++at1) {
      const Clock& x1 = *at1;
      if (at1 == quiet) {
        LLVMBasicBlockRef go1 = block();
        end1 = block("still");
        LLVMValueRef q = bytePtr(st, movedAt);
        LLVMBuildCondBr(B(), And(nonzero(And(which, x.ci64(2))), cmp(LLVMIntNE, load(x.i8, q), LLVMConstNull(x.i8))),
                        go1, end1);
        to(go1);
        store(LLVMConstNull(x.i8), q);
      }
      LLVMBasicBlockRef look = block(), moved = block(), done = block();
      LLVMBuildCondBr(B(), nonzero(And(which, x.ci64(x1.net ? 2 : 1))), look, done);
      to(look);
      nets.clear(), evaluated.clear(), evaluating.clear();
      body = &mine;
      if (x1.net) evaluateHere();
      V v = readRef(x1.obj, 0, 0, 1);
      body = nullptr;
      LLVMValueRef now = LLVMBuildZExt(B(), v.a, x.i8, ""), was = load(x.i8, bytePtr(st, x1.last));
      if (v.b) now = Or(now, up(LLVMBuildZExt(B(), v.b, x.i8, ""), 1));
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, now, was), moved, done);
      to(moved);
      store(now, bytePtr(st, x1.last));
      auto is = [&](LLVMValueRef p, uint64_t bit) {
        return cmp(LLVMIntEQ, p, LLVMConstInt(x.i8, bit, 0));
      };
      LLVMValueRef both = And(cmp(LLVMIntUGE, now, LLVMConstInt(x.i8, 2, 0)),
                              cmp(LLVMIntUGE, was, LLVMConstInt(x.i8, 2, 0)));  // Table 9-2: x to z is no edge
      LLVMValueRef rises = And(Or(is(was, 0), is(now, 1)), Not(both, 1)),
                   falls = And(Or(is(was, 1), is(now, 0)), Not(both, 1));
      LLVMValueRef m = load(x.i32, mask);
      for (auto& [g, edge] : x1.senses) {
        LLVMValueRef is1 = edge == 1 ? rises : edge == 2 ? falls : num(1, 1);
        m = Or(m, sel(is1, x.ci32(1u << bitOf(g)), x.ci32(0)));
        if (beyond(g))
          store(Or(load(x.i64, wokenPtr(g)), sel(is1, x.ci64(uint64_t(1) << (g - 31) % 64), x.ci64(0))), wokenPtr(g));
      }
      store(m, mask);
      LLVMBuildBr(B(), done);
      to(done);
    }
    if (end1) LLVMBuildBr(B(), end1), to(end1);
    LLVMBuildRet(B(), LLVMBuildZExt(B(), load(x.i32, mask), x.i64, ""));
    if (!d.settles) std::swap(none, wires);
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // The inputs that are not what they were mark who reads them; and the start.
  LLVMValueRef wakeFunction(LLVMValueRef undo) {
    if (!split) return nullptr;
    std::map<uint32_t, uint32_t> seen;
    for (auto& [u, who] : inputReaders) seen[u] = more(16, 8);
    begin(name + "_wake", x.voidTy, {});
    LLVMBasicBlockRef fresh = block(), go = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, load(x.i64, bytePtr(st, kFresh)), x.ci64(0)), fresh, go);
    to(fresh);
    store(x.ci64(0), bytePtr(st, kFresh));
    call(undo);
    LLVMBuildBr(B(), go);
    to(go);
    for (auto& [u, who] : inputReaders) {
      LLVMValueRef i = x.ci64(u), now = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "")),
                   p = bytePtr(st, seen[u]);
      LLVMBasicBlockRef then = block(), done = block();
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, now, load(x.i64, p)), then, done);
      to(then);
      store(now, p);
      mark(who);
      LLVMBuildBr(B(), done);
      to(done);
    }
    // Their unknown bits, seldom any: who reads such a one runs its slow version.
    LLVMValueRef are = load(x.i64, bytePtr(st, kInputs));
    LLVMBasicBlockRef look = block(), over = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntEQ, Or(are, load(x.i64, bytePtr(st, kInputsWere))), x.ci64(0)), over, look);
    to(look);
    store(are, bytePtr(st, kInputsWere));
    for (auto& [u, who] : inputReaders) {
      LLVMValueRef i = x.ci64(~uint64_t(u)), now = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "")),
                   p = bytePtr(st, seen[u] + 8);
      LLVMBasicBlockRef then = block(), done = block();
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, now, load(x.i64, p)), then, done);
      to(then);
      store(now, p);
      mark(who);
      for (uint32_t w = 0; w < who.size(); ++w)
        if (LLVMValueRef q = bytePtr(st, dimAt + 8 * uint64_t(w)); who[w]) store(Or(load(x.i64, q), x.ci64(who[w])), q);
      LLVMBuildBr(B(), done);
      to(done);
    }
    LLVMBuildBr(B(), over);
    to(over);
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // The groups the design's own clocks wake after `fired` ran, and those they wake.
  void chain(LLVMValueRef edges, LLVMValueRef tick, LLVMValueRef fired) {
    if (!d.settles && (clocks.empty() || !influences)) return;
    LLVMBasicBlockRef look = block(), more1 = block(), done = block();
    LLVMValueRef m = cell(x.i32, nullptr);
    const uint32_t mask = d.settles ? ~0u : influences;
    LLVMBuildCondBr(B(), nonzero(And(fired, x.ci32(mask))), look, done);
    to(look);
    LLVMValueRef woken = LLVMBuildTrunc(B(), call(edges, {x.ci64(1), x.ci64(3), x.ci32(0)}), x.i32, "");
    store(woken, m);
    LLVMBuildCondBr(B(), nonzero(woken), more1, done);
    to(more1);
    call(tick, {load(x.i32, m)});
    LLVMBuildCondBr(B(), nonzero(And(load(x.i32, m), x.ci32(mask))), look, done);
    to(done);
  }
  // `cycles` cycles of the groups `fired`. `alone`: nothing else is to happen meanwhile, so the
  // groups that the design's own clocks wake run too.
  // Stops before a cycle that comes to a system task (`check`), but for the first.
  LLVMValueRef runFunction(const std::string& suffix, bool alone, LLVMValueRef wake, LLVMValueRef tick,
                           LLVMValueRef edges, LLVMValueRef check1) {
    begin(name + suffix, x.i64, {x.i64, x.i64, x.i32});
    LLVMValueRef cycles = LLVMGetParam(fn, 3), fired = LLVMGetParam(fn, 4), n = cell(x.i64, x.ci64(0));
    if (wake) call(wake);
    LLVMBasicBlockRef loop = block("cycle"), done = block("done");
    LLVMBuildBr(B(), loop);
    to(loop);
    call(tick, {fired});
    if (alone) chain(edges, tick, fired);
    LLVMValueRef n1 = LLVMBuildAdd(B(), load(x.i64, n), x.ci64(1), "");
    store(n1, n);
    if (check1) {
      LLVMBasicBlockRef more1 = block("more");
      LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), more1, done);
      to(more1);
      LLVMBuildCondBr(B(), cmp(LLVMIntEQ, call(check1, {x.ci64(1), x.ci64(1), fired}), x.ci64(1)), loop, done);
    } else {
      LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), loop, done);
    }
    to(done);
    LLVMBuildRet(B(), check1 ? load(x.i64, n) : cycles);
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // One cycle of the groups `fired`, and of those that they wake; the inputs are what they were.
  LLVMValueRef stepOf(LLVMValueRef tick, LLVMValueRef edges) {
    if (!d.settles && (clocks.empty() || !influences)) return tick;
    begin(name + "_chain", x.voidTy, {x.i32});
    LLVMValueRef fired = LLVMGetParam(fn, 2);
    call(tick, {fired});
    chain(edges, tick, fired);
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // Whole periods of a clock (vd_steps): each step gives it a value, which wakes groups.
  LLVMValueRef windowFunction(LLVMValueRef wake, LLVMValueRef tick, LLVMValueRef edges) {
    begin(name + "_window", x.voidTy, {x.ptr});
    LLVMValueRef w = LLVMGetParam(fn, 2);
    auto field = [&](LLVMTypeRef t, size_t at) {
      return load(t, bytePtr(w, at));
    };
    LLVMValueRef cycles = field(x.i64, offsetof(vd_steps, cycles)), steps = field(x.i64, offsetof(vd_steps, steps)),
                 firedAt = field(x.ptr, offsetof(vd_steps, fired)), values = field(x.ptr, offsetof(vd_steps, values));
    LLVMValueRef at1[] = {field(x.i64, offsetof(vd_steps, run)), field(x.i64, offsetof(vd_steps, net))};
    LLVMValueRef run1 = LLVMBuildInBoundsGEP2(B(), x.i64, uni, &at1[0], 1, ""),
                 net = LLVMBuildInBoundsGEP2(B(), x.i64, uni, &at1[1], 1, "");
    LLVMValueRef n = cell(x.i64, x.ci64(0)), s = cell(x.i64, nullptr);
    bool outside = d.settles;
    for (const Clock& x1 : clocks) outside = outside || (x1.net && x1.outside);
    if (wake) call(wake);
    LLVMBasicBlockRef cycle1 = block("cycle"), step = block("step"), go = block(), next1 = block(), last = block(),
                      done = block("done");
    LLVMBuildBr(B(), cycle1);
    to(cycle1);
    store(x.ci64(0), s);
    LLVMBuildBr(B(), step);
    to(step);
    LLVMValueRef i = load(x.i64, s), v = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, values, &i, 1, ""));
    store(v, run1), store(v, net);
    if (wake) call(wake);
    LLVMValueRef fired = load(x.i32, LLVMBuildInBoundsGEP2(B(), x.i32, firedAt, &i, 1, ""));
    if (outside) fired = Or(fired, LLVMBuildTrunc(B(), call(edges, {x.ci64(1), x.ci64(2), x.ci32(0)}), x.i32, ""));
    LLVMBuildCondBr(B(), nonzero(fired), go, next1);
    to(go);
    call(tick, {fired});
    chain(edges, tick, fired);
    LLVMBuildBr(B(), next1);
    to(next1);
    LLVMValueRef i1 = LLVMBuildAdd(B(), load(x.i64, s), x.ci64(1), "");
    store(i1, s);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, i1, steps), step, last);
    to(last);
    LLVMValueRef n1 = LLVMBuildAdd(B(), load(x.i64, n), x.ci64(1), "");
    store(n1, n);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), cycle1, done);
    to(done);
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // Nets that others read (Shape::outs), when somebody looks.
  LLVMValueRef viewFunction(uint32_t part) {
    slow = true, trial = true, inView = true;
    forgetNeeds();
    std::map<uint32_t, std::vector<uint32_t>>
        kept1;  // what hangs on its past; of other logic the parts have kept what they read, not all it drives
    for (auto& [u, at1] : wires)
      if (d.sticks(u) || (d.settles && d.holds(u))) kept1.emplace(u, at1);
    std::swap(kept1, wires);
    std::vector<const Field*> mine;
    for (const Field& f : out.fields)
      if (f.kind == vd_field::Out && f.row == part) mine.push_back(&f);
    for (const Field* f : mine)
      for (uint32_t u : d.drivers[c.refs[f->ref].obj])
        if (c.drives(u, c.refs[f->ref].obj, c.refs[f->ref].elem, 0, f->width)) needHere(u);
    settleNeeds();
    begin(std::format("{}_view_{}", name, part), x.i64, {x.i64, x.i64, x.i32});
    places();
    // While no register has an unknown bit: without their planes, unless one comes from elsewhere.
    LLVMBasicBlockRef quick = block("quick"), full1 = block("full"), good = block("good");
    if (split)
      LLVMBuildBr(B(), quick);  // (each value it loads says whether it is known)
    else
      LLVMBuildCondBr(
          B(), cmp(LLVMIntEQ, Or(load(x.i64, bytePtr(st, kUnknown)), load(x.i64, bytePtr(st, kInputs))), x.ci64(0)),
          quick, full1);
    to(quick);
    checked = split;
    slow = false;
    bail = cell(x.i1, num(1, 0));
    LLVMValueRef bad = nullptr;
    std::vector<V> vs;
    evaluateHere();
    for (const Field* f : mine) {
      vs.push_back(netBits(c.refs[f->ref].obj, c.refs[f->ref].elem, 0, f->width));
      bad = Or(bad, vs.back().u);
    }
    bad = Or(bad, load(x.i1, bail));
    slow = true, checked = false, bail = nullptr;
    LLVMBuildCondBr(B(), bad, full1, good);
    to(good);
    for (size_t i = 0; i < mine.size(); ++i) {
      storeCell(vs[i].a, bytePtr(st, mine[i]->offset), mine[i]->width);
      storeCell(num(mine[i]->width, 0), bytePtr(st, mine[i][1].offset), mine[i]->width);
    }
    LLVMBuildRet(B(), x.ci64(1));
    to(full1);
    nets.clear(), evaluated.clear(), evaluating.clear();
    evaluateHere();
    for (const Field* f : mine) {
      const Ref& r = c.refs[f->ref];
      V v = netBits(r.obj, r.elem, 0, f->width);
      storeCell(v.a, bytePtr(st, f->offset), f->width);
      storeCell(v.b ? v.b : num(f->width, 0), bytePtr(st, f[1].offset), f->width);
    }
    LLVMBuildRet(B(), x.ci64(1));
    std::swap(kept1, wires);
    inView = false;
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "optsize");
    out.made.push_back(f);
    return f;
  }

  void tellLayout() {  // VAMSC_DIG_STATS=4: where everything lies in the state
    auto nameOf = [&](uint32_t o) {
      return std::string(k.scopes[k.objects[o].scope].path) + "." + std::string(k.symText(k.objects[o].name));
    };
    for (const Reg& r : regs)
      std::fprintf(stderr, "vamsc digital: %s[%u] %u bits at %u, unknown at %u\n", nameOf(c.refs[r.ref].obj).c_str(),
                   c.refs[r.ref].elem, r.w, r.at, r.plane);
    for (auto& [u, at] : wires)
      for (size_t i = 0; i < at.size(); ++i)
        if (const Driver r = given(u)[i]; true)
          std::fprintf(stderr, "vamsc digital: logic %u: %s[%u] %u bits at %u, unknown at %u\n", u,
                       nameOf(k.rep(r.obj)).c_str(), r.elem, r.width, at[i], at[i] + wirePlanes);
    for (size_t i = 0; i < parts.size(); ++i) {
      std::fprintf(stderr, "vamsc digital: part %zu, cost %u:", i, parts[i].cost);
      for (uint32_t pi : parts[i].procs)
        std::fprintf(stderr, " process %u of %s", pi, std::string(k.scopes[k.processes[pi].second].path).c_str());
      for (uint32_t u : parts[i].units) std::fprintf(stderr, " %u", u);
      std::fputc('\n', stderr);
    }
  }

  FlowKernel make(const std::string& prefix) {
    name = prefix;
    findClocks();
    cut();
    layout();
    auto version = [&](Part& p, uint32_t i, bool isSlow, bool isTrial) {
      late.assign(regs.size(), 0);
      if (!isTrial && i >= numLogic) late = p.again[isSlow];
      LLVMValueRef f = i < numLogic ? logicFunction(p, i, isSlow, isTrial) : partFunction(p, i, isSlow, isTrial);
      if (isTrial) {
        const bool large = !isSlow && instructionCount(f) > kMostCode;
        LLVMDeleteFunction(f), out.made.pop_back();
        if (large) throw Refuse{"a body of more than 100,000 instructions", kNone32, false, true};
      }
      return f;
    };
    if (const char* e = std::getenv("VAMSC_DIG_STATS"); e && e[0] == '4') tellLayout();
    if (k.plan.wide()) out.wokenAt = more(8 * ((numBeyond() + 63) / 64), 8);
    if (split)
      pendAt = more(8 * actWords(), 64), openAt = more(8 * actWords(), 64), dimAt = more(8 * actWords(), 64),
      murkyAt = more(8 * actWords(), 64);
    for (bool isTrial : {true, false}) {
      for (uint32_t i = 0; i < parts.size(); ++i) parts[i].fast = version(parts[i], i, false, isTrial);
      for (uint32_t i = 0; i < parts.size(); ++i) parts[i].slow = version(parts[i], i, true, isTrial);
      if (isTrial && split) arrange(), findReaders();
    }
    fastStops = parts.back().stops[0];
    LLVMValueRef fast = parts.back().fast, other = parts.back().slow, undo = nullptr, step = nullptr;
    if (split) {
      for (uint32_t i = numLogic; i < parts.size(); ++i)
        for (int v = 0; v < 2; ++v)
          if (!parts[i].shadows.empty() || !parts[i].log.empty()) parts[i].commit[v] = commitFunction(parts[i], i, v);
      undo = undoFunction();
      step = stepFunction(false);
    } else {
      other = wrapSlow(other);
    }
    LLVMValueRef tick = split ? step : tickFunction(fast, other), wake = wakeFunction(undo),
                 logic = split && numLogic ? stepFunction(true) : nullptr;
    LLVMValueRef edges = clocks.empty() && !d.settles ? nullptr : edgesFunction(wake, logic);
    for (uint32_t i = numLogic; i < parts.size(); ++i) {
      Part& p = parts[i];
      for (uint32_t pi : p.procs) findTasks(p, pi);
      if (p.says.empty()) continue;
      for (const Clock& x1 : clocks)
        for (auto& [g, edge] : x1.senses) out.asksLate = out.asksLate || g == p.group;
      for (int v = 0; v < 2; ++v) p.ask[v] = askFunction(p, i, v);
    }
    if (!out.says.empty()) out.check = checkFunction(wake, logic);
    out.run = runFunction("", true, wake, tick, edges, out.check);
    out.single = !edges ? out.run : runFunction("_single", false, wake, tick, edges, out.check);
    out.window = windowFunction(wake, tick, edges);
    out.edges = edges;
    for (uint32_t p = 0; p < numViews(); ++p) out.views.push_back(viewFunction(p));
    out.bytes = static_cast<uint32_t>((stateEnd + 63) / 64 * 64);
    out.parts = static_cast<uint32_t>(parts.size()), out.logic = numLogic;
    for (const Clock& x1 : clocks) out.clockNets = out.clockNets || x1.net;
    out.clockNets = out.clockNets || d.settles;
    out.wake = wake, out.tick = tick, out.step = stepOf(tick, edges);
    return std::move(out);
  }
  // The slow version of a component in one part says itself what it left unknown.
  LLVMValueRef wrapSlow(LLVMValueRef f) {
    begin(name + "_rest", x.voidTy, {});
    call(f);
    lookForUnknown();
    LLVMBuildRetVoid(B());
    LLVMValueRef g = end();
    x.attr(g, LLVMAttributeFunctionIndex, "noinline");
    out.made.push_back(g);
    return g;
  }
};

}  // namespace

void deleteFunction(LLVMValueRef f) {
  LLVMReplaceAllUsesWith(
      f, LLVMConstNull(LLVMTypeOf(f)));  // (a table of functions may name it: nobody uses that one either)
  LLVMDeleteFunction(f);
}

std::pair<double, double> flowCosts(Unit& x, Design& d, const Shape& c, Uniforms& uniforms) {
  try {
    return Flow(x, d, c, uniforms).costs();
  } catch (const Refuse&) {  // it cannot be one
    return {HUGE_VAL, 0};
  }
}

FlowKernel emitFlow(Unit& x, Design& d, const Shape& c, Uniforms& uniforms, const std::string& name) {
  Flow f(x, d, c, uniforms);
  try {
    return f.make(name);
  } catch (const Refuse&) {
    if (f.fn) deleteFunction(f.fn);
    for (size_t i = f.out.made.size(); i-- > 0;) deleteFunction(f.out.made[i]);
    throw;
  }
}

}  // namespace vams::be::cyc
