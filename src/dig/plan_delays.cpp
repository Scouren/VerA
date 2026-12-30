// The planner (planner.h): delays of the design itself, `assign #1 y = a;` and module paths (clause 14), in the plan.
//
// An assignment with a delay is a unit of the sweep like any other. On the event queue the unit sends its value on its
// way (Kernel::evalAssign), as it always did. In a component kernel it is logic without a delay, and that is right when
// nobody can tell: everything that a change has started is over before anything else happens, and every clocked process
// has taken what it takes when it would have. The first is a question of the moment (Kernel::settledStep: nothing
// happens for `Plan::Delays::reach`). The second is one of the design, asked here once, by the times at which a change
// of a variable from outside (a *root*) arrives:
//
//   * a clock hangs on one path of logic: no pulse can come of two ways of different length;
//   * what a clocked process reads is still what it was before the change when the latest of its clocks has arrived, for
//     that is what a kernel gives it;
//   * the same margins, plus their limits, for the signals of timing checks, so that none can report anything.
//
// A design that does not keep to this is planned without its delayed assignments, as if they were somebody else's.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>

#include "planner.h"

namespace vams::dig::planning {

using Mode = Plan::Mode;

namespace {
constexpr uint64_t kMostWork = 200'000'000;  // roots times reads

// When a change may arrive after that of the root, in half ticks: an odd one is that of what a `<=` writes, which comes
// after all that is active at that tick, until it meets a delay.
struct Span {
  uint64_t first = ~uint64_t(0), last = 0;
  static Span ticks(uint64_t first, uint64_t last) { return {2 * first, 2 * last}; }
  bool any() const { return first <= last; }
  void add(const Span& s) { first = std::min(first, s.first), last = std::max(last, s.last); }
  Span later(const Span& by) const {
    auto sum = [](uint64_t at, uint64_t d) {
      return d ? (at & ~uint64_t(1)) + d : at;
    };
    return any() ? Span{sum(first, by.first), sum(last, by.last)} : *this;
  }
  Span written() const { return any() ? Span{first | 1, last | 1} : *this; }
  // Whether it comes at least so many ticks after all of `before`.
  bool follows(const Span& before, uint64_t limit) const {
    return first > before.last && first / 2 - before.last / 2 >= limit;
  }
};
constexpr Span kNow{0, 0};
}  // namespace

bool Planner::hasDelay(const ContAssign& a) const {
  return a.delays || k.pathDelayed(a);
}

// A delay that is the same all the time.
bool Planner::delayFits(const ContAssign& a) const {
  if (!a.delays) return true;  // (a module path's are constants: 14.3)
  return std::all_of(a.delay, a.delay + a.delays,
                     [&](uint32_t e) { return k.exprs[e].op == EOp::Const || k.exprs[e].op == EOp::RealConst; });
}

bool Planner::someDelay() const {
  return std::ranges::any_of(k.assigns, [&](const ContAssign& a) { return !a.collapsed && hasDelay(a); });
}

struct Planner::Arrivals {
  Planner& planner;
  Kernel& k = planner.k;
  Plan& p = planner.p;
  const uint32_t numUnits = static_cast<uint32_t>(p.units.size());
  const uint32_t nObj = static_cast<uint32_t>(k.objects.size());
  // Who writes, a number each: a unit of the sweep, or numUnits + a clocked process.
  struct Writer {
    uint32_t elem, who;
    Bits bits;
  };
  std::vector<std::vector<Writer>> writers;  // per object, by element
  struct Read {
    uint32_t obj;
    uint32_t from, to;  // its writers, in `sources`
  };
  std::vector<uint32_t> sources;
  std::vector<Read> reads;
  std::vector<uint32_t> firstRead;  // per unit: in `reads`
  std::vector<Span> delay;          // per unit
  struct Sensed {
    Read from;
    uint32_t obj, edge;
    std::vector<Read> reads;  // what the process reads when this has woken it
  };
  struct Clocked {
    uint32_t process;
    uint64_t delay;  // `q <= #1 d`
    std::vector<Sensed> senses;
    Span woken;                       // by the root at work ...
    uint32_t by = kNone32, edge = 0;  // ... through this variable, and which way (0: either)
    uint64_t latest = 0;              // ... by any
    bool ever = false;
  };
  std::vector<Clocked> clocked;
  std::vector<std::vector<uint32_t>> inScope;  // per scope: the processes of the plan
  struct Check {
    Read ref, data;
    bool two = false;
    uint32_t id = 0;
    uint64_t limit = 0;
    Span refs;  // of all roots that are clocks
  };
  std::vector<Check> checks;
  // Of the root at work: when a change of it arrives over logic alone, and when what it has clocked does.
  uint32_t root = kNone32, rootEdge = 0;  // 1: it rises, 2: it falls, 0: either
  std::vector<Span> direct, launched;     // per writer
  std::vector<uint64_t> latest;           // ... in ticks, of all roots
  uint64_t limits = 0, single = 0;

  explicit Arrivals(Planner& from) : planner(from) {}

  // Null: the kernels can take the delays (Plan::delays says how). Else why not.
  const char* run() {
    if (const char* why = unfit()) return why;
    findWriters();
    findReads();
    if (const char* why = findChecks()) return why;
    const std::vector<uint32_t> roots = findRoots();
    if (roots.size() * (reads.size() + 1) > kMostWork) return "too many variables from outside";
    latest.assign(numUnits + clocked.size(), 0);
    p.delays.root.assign(nObj, 0);
    std::vector<uint32_t> data;
    for (const uint32_t o : roots) {
      follow(o);
      uint8_t is = 0;
      for (const uint32_t turn : k.objects[o].width == 1 ? std::vector<uint32_t>{1, 2} : std::vector<uint32_t>{0}) {
        rootEdge = turn;
        if (const char* why = wake(is)) return why;
        if (!is) continue;
        launch();
        if (const char* why = captures()) return why;
        if (const char* why = keepsChecks()) return why;
      }
      p.delays.root[o] = is;
      if (!is) data.push_back(o);
    }
    for (const uint32_t o : data) {
      follow(o);
      if (std::ranges::any_of(checks, [&](const Check& c) { return at(c.ref, direct).any(); }))
        return "the reference of a timing check is no clock";
      if (comesEarly()) p.delays.root[o] |= Plan::Delays::kEarly;
    }
    p.delays.on = true, p.delays.reach = std::ranges::max(latest) + limits, p.delays.looks = lastLook();
    p.delays.quiet = std::max(limits, single);
    return nullptr;
  }

  const char* unfit() const {
    if (!k.closed) return "time is somebody else's";
    if (!k.gates.empty() || !k.switches.empty() || !k.plas.empty()) return "a primitive of the event queue";
    if (!k.netDelays.empty()) return "a net with a delay";
    std::vector<uint8_t> constant(numUnits, 0);
    for (const Plan::Batch& b : p.batches)
      for (uint32_t u = b.first; u < b.first + b.count; ++u) constant[u] = b.constant;
    for (uint32_t u = 0; u < p.queuedUnits; ++u)
      if (p.units[u].id != kNone32 && !constant[u]) return "somebody waits for the logic, or it holds a value";
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (!p.swept[i] && !k.assigns[i].collapsed && !k.assigns[i].drivers.empty())
        return "an assignment is one of the event queue";
    for (uint32_t u = 0; u < numUnits; ++u) {
      if (p.units[u].id == kNone32) continue;
      if (p.loops[u]) return "a loop of the logic";
      if (p.keep(u) != Plan::Keep::Nothing) return "a latch";
    }
    if (p.late) return "logic that writes with <=";
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (p.mode[i] == Mode::Group &&
          std::ranges::any_of(planner.bodies[i].writes, [&](const Write& w) { return p.observed[w.to.obj] == 1; }))
        return "somebody waits for a register";
    return std::ranges::contains(p.mode, Mode::Group) ? nullptr : "no clocked process";
  }

  void addWriter(const Bits& b, uint32_t who) { writers[b.obj].push_back({b.elem, who, b}); }
  void findWriters() {
    writers.resize(nObj);
    inScope.resize(k.scopes.size());
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (planner.inPlan(i)) inScope[k.processes[i].second].push_back(i);
    delay.assign(numUnits, kNow);
    for (uint32_t u = 0; u < numUnits; ++u) {
      const Plan::Unit& un = p.units[u];
      if (un.id == kNone32) continue;
      if (un.proc) {
        for (const Write& w : planner.bodies[un.id].writes) addWriter(w.to, u);
        continue;
      }
      for (const Bits& b : planner.assignWrites[un.id]) addWriter(b, u);
      delay[u] = delayOf(k.assigns[un.id]);
      single = std::max(single, delay[u].last / 2);
    }
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      if (p.mode[i] != Mode::Group) continue;
      const uint32_t who = numUnits + static_cast<uint32_t>(clocked.size());
      for (const Write& w : planner.bodies[i].writes) addWriter(w.to, who);
      clocked.push_back({i, planner.bodies[i].delay, {}, {}});
    }
    for (std::vector<Writer>& ws : writers) std::ranges::stable_sort(ws, {}, &Writer::elem);
  }

  // `edge`: of a change of one bit from 0 to 1 (1), or from 1 to 0 (2); 0: of any.
  Span delayOf(const ContAssign& a, uint32_t edge = 0) const {
    Span s;
    auto add = [&](uint64_t d) {
      s.add(Span::ticks(d, d));
    };
    if (a.delays) {
      for (uint32_t i = 0; i < a.delays; ++i)
        if (!edge || i == std::min(edge, uint32_t(a.delays)) - 1) add(k.delayOf(a.delay[i], a.scope));
      return s;
    }
    if (!k.pathDelayed(a)) return kNow;
    for (const uint32_t id : k.portPaths.at(a.pathOut))
      for (uint32_t i = 0; i < 12; ++i)
        if (!edge || i == edge - 1) add(k.paths[id].delay[i]);
    const auto style = k.pulseStyles.find(a.pathOut);
    const bool atOnce = style != k.pulseStyles.end() && style->second.onDetect;  // an x as soon as a pulse is known
    if (atOnce || !everyWayHasPath(a.pathOut)) s.first = 0;
    return s;
  }

  // Whether every input port of the module that the output hangs on is, as a whole, the source of a path to all of it
  // that is always one (14.2.4: without a condition, or with an `ifnone`): else a change may come out at once.
  bool everyWayHasPath(uint32_t port) const {
    const uint32_t scope = k.objects[port].scope;
    std::vector<uint32_t> todo{k.rep(port)}, objs;
    std::set<uint32_t> seen;
    auto itemsOf = [&](uint32_t i) -> const std::vector<EventItem>& {
      return k.eventControls[k.codes[k.processes[i].first].ins[0].a].items;
    };
    auto wakesBy = [&](uint32_t o, uint8_t edge) {
      return std::ranges::any_of(inScope[scope], [&](uint32_t i) {
        return std::ranges::any_of(itemsOf(i), [&](const EventItem& it) {
          return it.edge == edge && k.exprs[it.expr].op == EOp::Read && k.rep(k.exprs[it.expr].a) == o;
        });
      });
    };
    auto isSource = [&](uint32_t o) {
      return std::ranges::any_of(k.portPaths.at(port), [&](uint32_t id) {
        const PathRt& x = k.paths[id];
        if ((x.cond != kNone32 && !x.ifnone) || (x.edge && !wakesBy(o, x.edge)) || x.srcTime.size() > 1 || x.dstLo ||
            x.dstWidth != k.objects[port].width)
          return false;
        for (size_t i = 0; i < x.srcs.size(); ++i)
          if (k.rep(x.srcs[i]) == o && !x.srcLo[i] && x.srcWidth[i] == k.objects[o].width) return true;
        return false;
      });
    };
    while (!todo.empty()) {
      const uint32_t o = todo.back();
      todo.pop_back();
      if (!seen.insert(o).second || (o != k.rep(port) && isSource(o))) continue;
      if (k.objects[o].scope != scope || seen.size() > 1000) return false;
      objs.clear();
      if (k.objects[o].isPort && o != k.rep(port)) return false;  // an input without a path
      for (uint32_t d : o < k.objDrivers.size() ? k.objDrivers[o] : std::vector<uint32_t>())
        if (planner.ownerOf[d] != kNone32) k.collectReads(k.assigns[planner.ownerOf[d]].expr, objs);
      for (uint32_t i : inScope[scope])
        if (std::ranges::any_of(planner.bodies[i].writes, [&](const Write& w) { return w.to.obj == o; })) {
          for (const EventItem& it : itemsOf(i))
            k.collectReads(it.expr, objs);  // (what wakes it: a register changes at no other time)
          if (p.mode[i] == Mode::Sweep)
            for (const auto& [pc, b] : planner.bodies[i].reads) objs.push_back(b.obj);
        }
      for (uint32_t r : objs) todo.push_back(k.rep(r));
    }
    return true;
  }

  Read readOf(const Bits& b) {
    Read r{b.obj, static_cast<uint32_t>(sources.size()), 0};
    const std::vector<Writer>& ws = writers[b.obj];
    auto take = [&](const Writer& w) {
      if (overlap(w.bits, b)) sources.push_back(w.who);
    };
    if (b.elem == kAny) {
      for (const Writer& w : ws) take(w);
    } else {
      const auto [from, to] = std::ranges::equal_range(ws, b.elem, {}, &Writer::elem);
      for (auto w = from; w != to; ++w) take(*w);
      for (size_t i = ws.size(); i-- > 0 && ws[i].elem == kAny;) take(ws[i]);
    }
    std::sort(sources.begin() + r.from, sources.end());
    sources.erase(std::unique(sources.begin() + r.from, sources.end()), sources.end());
    r.to = static_cast<uint32_t>(sources.size());
    return r;
  }
  Read readOf(uint32_t expr) {  // all that an expression reads, as one
    std::vector<Bits> bits;
    planner.reads(expr, whole(k.exprs[expr].width), bits);
    std::vector<uint32_t> all;
    Read r{bits.size() == 1 ? bits[0].obj : kNone32, 0, 0};
    for (const Bits& b : bits) {
      const Read one = readOf(b);
      all.insert(all.end(), sources.begin() + one.from, sources.end());
    }
    r.from = static_cast<uint32_t>(sources.size());
    sources.insert(sources.end(), all.begin(), all.end());
    r.to = static_cast<uint32_t>(sources.size());
    return r;
  }

  void findReads() {
    firstRead.assign(numUnits + 1, 0);
    for (uint32_t u = 0; u < numUnits; ++u) {
      firstRead[u] = static_cast<uint32_t>(reads.size());
      const Plan::Unit& un = p.units[u];
      if (un.id == kNone32) continue;
      if (un.proc)
        for (const auto& [pc, b] : planner.bodies[un.id].reads) reads.push_back(readOf(b));
      else
        for (const Bits& b : planner.assignReads[un.id]) reads.push_back(readOf(b));
    }
    firstRead[numUnits] = static_cast<uint32_t>(reads.size());
    for (Clocked& c : clocked)
      for (const auto& [o, edge] : planner.sense[c.process]) {
        Sensed s{readOf(Bits{o, k.objects[o].count == 1 ? 0 : kAny, 1, 0, 1}), o, edge, {}};
        const std::vector<uint8_t> comes = reachable(planner.flat[c.process], o, edge);
        for (const auto& [pc, b] : planner.bodies[c.process].reads)
          if (comes[pc] && k.passedOn(planner.ownerOf, b.obj) != o) s.reads.push_back(readOf(b));
        c.senses.push_back(std::move(s));
      }
  }

  // The statements that the process can come to when variable `o` has just risen (edge 1) or fallen (2):
  // `if (!rn) q <= 0; else q <= d;` does not look at `d` when rn falls.
  std::vector<uint8_t> reachable(const Code& c, uint32_t o, uint32_t edge) const {
    std::vector<uint8_t> comes(c.ins.size() + 1, 0);
    std::vector<uint32_t> todo{1};
    while (!todo.empty()) {
      const uint32_t pc = todo.back();
      todo.pop_back();
      if (pc >= c.ins.size() || std::exchange(comes[pc], 1)) continue;
      const Instr& in = c.ins[pc];
      const std::optional<bool> is = in.op == SOp::JumpIfNot ? truth(in.b, o, edge == 1) : std::nullopt;
      if (is)
        todo.push_back(*is ? pc + 1 : in.a);
      else
        planner.successors(c, pc, [&](uint32_t to) { todo.push_back(to); });
    }
    return comes;
  }
  // What a condition is that asks for `o` alone, which has this value.
  std::optional<bool> truth(uint32_t expr, uint32_t o, bool value) const {
    const Expr& e = k.exprs[expr];
    switch (e.op) {
      case EOp::Read:
        return e.width == 1 && k.passedOn(planner.ownerOf, k.rep(e.a)) == o ? std::optional<bool>(value) : std::nullopt;
      case EOp::BitNot:
        if (e.width != 1) return std::nullopt;
        [[fallthrough]];
      case EOp::LogNot:
        if (const auto of = truth(e.a, o, value)) return !*of;
        return std::nullopt;
      default: return std::nullopt;
    }
  }

  const char* findChecks() {
    using Kind = sim::TimingCheckKind;
    for (uint32_t i = 0; i < k.timingChecks.size(); ++i) {
      const TimingCheckRt& t = k.timingChecks[i];
      const sim::TimingCheckSpec& s = t.check.spec();
      Check c;
      c.id = i, c.limit = std::max({s.limit, s.limit2, s.threshold});
      switch (s.kind) {
        case Kind::Setup:
        case Kind::Hold:
        case Kind::Setuphold:
        case Kind::Recovery:
        case Kind::Removal:
        case Kind::Recrem: c.two = true; break;
        case Kind::Period:
        case Kind::Width: break;
        default: return "a timing check that reports lateness";
      }
      if (!planner.fusable(t.refExpr) || (c.two && !planner.fusable(t.dataExpr)))
        return "a timing check of an expression";
      c.ref = readOf(t.refExpr);
      if (c.two) c.data = readOf(t.dataExpr);
      limits = std::max(limits, c.limit + std::max(t.refDelay, t.dataDelay));
      checks.push_back(c);
    }
    return nullptr;
  }

  // The variables that somebody writes from outside while time goes on, and the logic, a clocked process or an edge list
  // reads.
  std::vector<uint32_t> findRoots() const {
    std::vector<uint8_t> named(nObj, 0), given(planner.writtenLater);
    auto name = [&](const Read& r) {
      if (r.obj != kNone32) named[r.obj] = 1;
    };
    for (const Read& r : reads) name(r);
    for (const Clocked& c : clocked)
      for (const Sensed& s : c.senses) {
        name(s.from);
        for (const Read& r : s.reads) name(r);
      }
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (p.mode[i] == Mode::Exact)
        for (uint32_t o : planner.written(k.codes[k.processes[i].first])) given[o] = 1;
    std::vector<uint32_t> roots;
    for (uint32_t o = 0; o < nObj; ++o)
      if (named[o] && given[o]) roots.push_back(o);
    return roots;
  }

  Span at(const Read& r, const std::vector<Span>& of) const {
    Span s = r.obj == root && &of == &direct ? kNow : Span{};
    for (uint32_t i = r.from; i < r.to; ++i) s.add(of[sources[i]]);
    return s;
  }
  Span either(const Read& r) const {
    Span s = at(r, direct);
    s.add(at(r, launched));
    return s;
  }
  Span arrival(const Read& r, sim::EdgeSet edges) const {  // of these edges alone, if there is one way
    if (!at(r, direct).any() || at(r, launched).any() || !oneWay(r)) return either(r);
    const Edge e = along(r);
    const bool other = (e.edge == 1 && edges == sim::kNegedge) || (e.edge == 2 && edges == sim::kPosedge);
    return other ? Span{} : e.when;
  }
  void spread(std::vector<Span>& of) {  // over the logic, in its order
    for (uint32_t u = 0; u < numUnits; ++u) {
      Span s;
      for (uint32_t r = firstRead[u]; r < firstRead[u + 1]; ++r) s.add(at(reads[r], of));
      of[u] = s.later(delay[u]);
      if (s.any()) latest[u] = std::max(latest[u], of[u].last / 2);
    }
  }
  void follow(uint32_t o) {
    root = o;
    direct.assign(numUnits + clocked.size(), {}), launched.assign(direct.size(), {});
    spread(direct);
  }

  // Which clocked processes the root wakes. `is`: Plan::Delays::root.
  const char* wake(uint8_t& is) {
    for (Clocked& c : clocked) {
      c.woken = {}, c.by = kNone32;
      for (const Sensed& s : c.senses) {
        if (!at(s.from, direct).any()) continue;
        if (!oneWay(s.from)) return "a clock that two ways of the logic make";
        is |= Plan::Delays::kClock | (s.obj != root ? Plan::Delays::kOverLogic : 0);
        const Edge e = along(s.from);
        if (s.edge && e.edge && s.edge != e.edge) continue;
        if (c.by != kNone32 && c.by != s.obj) return "one variable wakes a process in two ways";
        c.woken = e.when, c.by = s.obj, c.edge = e.edge, c.latest = std::max(c.latest, e.when.last), c.ever = true;
      }
    }
    return nullptr;
  }
  // A change of the root comes to `r` over one unit, out of one thing that it reads: that unit; and `r` is what it
  // reads. kNone32: over several.
  uint32_t stepBack(Read& r) const {
    uint32_t by = kNone32, count = 0;
    for (uint32_t i = r.from; i < r.to; ++i)
      if (direct[sources[i]].any()) by = sources[i], ++count;
    if (count != 1) return kNone32;
    count = 0;
    for (uint32_t n = firstRead[by]; n < firstRead[by + 1]; ++n)
      if (at(reads[n], direct).any()) r = reads[n], ++count;
    return count == 1 ? by : kNone32;
  }
  bool oneWay(Read r) const {  // from the root to there
    while (r.obj != root)
      if (stepBack(r) == kNone32) return false;
    return true;
  }
  // The change of the root when it arrives there on its one way: that of a rise and that of a fall may take different
  // times.
  struct Edge {
    uint32_t edge;  // as rootEdge
    Span when;
  };
  Edge along(Read r) const {
    if (r.obj == root) return {rootEdge, kNow};
    const Edge any{0, at(r, direct)};
    const uint32_t unit = stepBack(r);
    if (unit == kNone32 || p.units[unit].proc) return any;
    const ContAssign& a = k.assigns[p.units[unit].id];
    const int turns = k.lvals[a.lval].width == 1 ? direction(a.expr, r.obj) : 0;
    const Edge from = along(r);
    if (!turns || !from.edge) return any;
    const uint32_t edge = turns > 0 ? from.edge : 3 - from.edge;
    return {edge, from.when.later(delayOf(a, edge))};
  }
  // Which way the value of one bit goes when `o`, which it reads once, goes up: 1 up, -1 down, 0 who knows.
  int direction(uint32_t expr, uint32_t o) const {
    const Expr& e = k.exprs[expr];
    if (e.width != 1) return 0;
    switch (e.op) {
      case EOp::Read: return k.rep(e.a) == o;
      case EOp::BitNot:
      case EOp::LogNot: return -direction(e.a, o);
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::LogAnd:
      case EOp::LogOr: return direction(e.a, o) + direction(e.b, o);
      default: return 0;
    }
  }

  void launch() {
    for (uint32_t i = 0; i < clocked.size(); ++i) {
      const Clocked& c = clocked[i];
      launched[numUnits + i] = c.woken.later(Span::ticks(c.delay, c.delay)).written();
      if (c.woken.any()) latest[numUnits + i] = std::max(latest[numUnits + i], launched[numUnits + i].last / 2);
    }
    spread(launched);
  }

  // What the woken processes read has not changed yet.
  const char* captures() const {
    for (const Clocked& c : clocked)
      for (const Sensed& s : c.senses) {
        if (at(s.from, launched).any()) return "a register makes a clock";
        if (s.obj != c.by || (s.edge && c.edge && s.edge != c.edge)) continue;
        for (const Read& r : s.reads) {
          if (r.obj != root && at(r, direct).any()) return "a clock is data of what it wakes";
          if (const Span is = at(r, launched); is.any() && !is.follows(c.woken, 0)) return "data may overtake a clock";
        }
      }
    return nullptr;
  }

  // No check can report anything of what this root starts.
  const char* keepsChecks() {
    for (Check& c : checks) {
      const TimingCheckRt& t = k.timingChecks[c.id];
      const Span ref = arrival(c.ref, t.check.spec().refEdges).later(Span::ticks(t.refDelay, t.refDelay));
      if (!c.two) {
        if (ref.any() && (at(c.ref, launched).any() || !oneWay(c.ref)))
          return "a $width or $period of a signal that may pulse";
        continue;
      }
      const Span data = either(c.data).later(Span::ticks(t.dataDelay, t.dataDelay));
      c.refs.add(ref);
      if (ref.any() && data.any() && !data.follows(ref, c.limit) && !ref.follows(data, c.limit))
        return "a timing check may report";
    }
    return nullptr;
  }

  // After how long everything that somebody outside the plan reads has its value.
  uint64_t lastLook() const {
    std::vector<uint8_t> read(p.threadReads);
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (p.mode[i] == Mode::Exact) planner.markReads(k.codes[k.processes[i].first], read);
    uint64_t last = 0;
    for (uint32_t o = 0; o < nObj; ++o)
      for (uint32_t w = 0; read[o] && w < writers[o].size(); ++w) last = std::max(last, latest[writers[o][w].who]);
    return last;
  }

  // Whether a change of this root, which wakes nobody, may be seen by a process that is woken at the same time, or by
  // a check of such a clock.
  bool comesEarly() const {
    for (const Clocked& c : clocked)
      for (const Sensed& s : c.senses)
        for (const Read& r : s.reads)
          if (c.ever && r.obj != root && at(r, direct).any() && at(r, direct).first <= c.latest) return true;
    return std::ranges::any_of(checks, [&](const Check& c) {
      const uint64_t copied = k.timingChecks[c.id].dataDelay;
      const Span data = at(c.data, direct).later(Span::ticks(copied, copied));
      return c.two && data.any() && c.refs.any() && !data.follows(c.refs, c.limit);
    });
  }
};

const char* Planner::takeDelays() {
  return Arrivals(*this).run();
}

}  // namespace vams::dig::planning

namespace vams::dig {

// An input port of a module with a specify block is a net of its own, a copy of what it is connected to. The clocked
// processes that wait for such copies of one net wait for that, and have one edge list. For the copies of a variable it
// is the first of them: the variable may have its value from the beginning, but they have an edge at time 0.
uint32_t Kernel::passedOn(const std::vector<uint32_t>& ownerOf, uint32_t o) const {
  auto source = [&](uint32_t net) {  // what it is a copy of, or kNone32
    if (net >= objDrivers.size() || objDrivers[net].size() != 1 || objects[net].width != 1) return kNone32;
    const uint32_t by = ownerOf[objDrivers[net][0]];
    if (by == kNone32 || !plan.swept[by] || assigns[by].delays || pathDelayed(assigns[by])) return kNone32;
    const Expr& e = exprs[assigns[by].expr];
    return e.op == EOp::Read && objects[rep(e.a)].width == 1 ? rep(e.a) : kNone32;
  };
  for (uint32_t n = 0; n < 64; ++n) {
    const uint32_t from = source(o);
    if (from == kNone32) return o;
    if (objects[from].kind != ObjKind::Var) {
      o = from;
      continue;
    }
    for (const Watch& w : watchers[from])
      if (w.kind == Watch::Assign && assigns[w.id].drivers.size() == 1)
        if (const uint32_t copy = rep(drivers[assigns[w.id].drivers[0]].obj); source(copy) == from)
          o = std::min(o, copy);
    return o;
  }
  return o;
}

}  // namespace vams::dig
