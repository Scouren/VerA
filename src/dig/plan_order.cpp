// The planner (planner.h), last part: every process and assignment has its mode; here the logic gets its order
// (`order`: the units, who is evaluated by events, what a unit keeps, who marks whom) and the clocked processes their
// groups (`groups`).
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <ranges>

#include "planner.h"

namespace vams::dig::planning {

using Keep = Plan::Keep;

void Planner::clocks(uint32_t code) {
  const Code& c = k.codes[code];
  for (uint32_t end = 0; end < c.ins.size(); ++end) {
    if (c.ins[end].op != SOp::Jump || c.ins[end].a >= end || (c.ins[end].flags & 1)) continue;
    Plan::Clock x;
    x.code = code, x.head = c.ins[end].a, x.obj = kNone32;
    uint32_t pc = x.head;
    if (c.ins[pc].op == SOp::RepeatTest) x.counted = true, ++pc;
    bool fits = (end - pc) % 2 == 0 && end > pc;
    for (; fits && pc < end; pc += 2) {
      const Instr &d = c.ins[pc], &a = c.ins[pc + 1];
      std::vector<uint32_t> objs;
      fits = d.op == SOp::Delay && a.op == SOp::Assign;
      if (!fits) break;
      k.collectReads(d.b, objs);
      const LVal& l = k.lvals[a.a];
      fits = objs.empty() && l.op == LOp::Whole && l.obj != kNone32 && l.width == 1 && !l.isReal && l.index == kNone32;
      if (!fits) break;
      uint32_t o = k.rep(l.obj);
      fits = (x.obj == kNone32 || x.obj == o) && k.objects[o].kind == ObjKind::Var && !k.objects[o].isAuto &&
             k.objects[o].dims.empty();
      x.obj = o, x.scope = d.scope;
      Plan::Clock::Step s;
      s.delay = d.b;
      k.collectReads(a.b, objs);
      if (objs.empty()) {
        Bit v = k.exprs[a.b].isReal() ? Bit::X : k.evalVec(a.b).bit(0);
        fits = fits && (v == Bit::Zero || v == Bit::One);
        s.value = v == Bit::One;
      } else {
        uint32_t e = a.b;
        while (k.exprs[e].op == EOp::Resize && k.exprs[k.exprs[e].a].width == 1) e = k.exprs[e].a;
        const Expr& inv = k.exprs[e];
        fits = fits && (inv.op == EOp::BitNot || inv.op == EOp::LogNot) && k.exprs[inv.a].op == EOp::Read &&
               k.rep(k.exprs[inv.a].a) == o;
        s.value = 2;
      }
      x.steps.push_back(s);
    }
    if (!fits) continue;
    for (const Plan::Sense* s = p.senses.begin(x.obj); s != p.senses.end(x.obj); ++s)
      fits = fits && s->target < p.groups.size() && s->target < (p.wide() ? 31u : 32u) && s->edge != 0 &&
             !p.groups[s->target].batches[0].alone;
    if (fits && (p.senses.begin(x.obj) != p.senses.end(x.obj) || p.objFan.begin(x.obj) != p.objFan.end(x.obj)))
      p.clocks.push_back(std::move(x));
  }
}

// The units of the sweep: those with an event each in the order they were bound, then the others in dependency order
// (longest path from the inputs; a loop is entered at its first member), equal shapes of one level next to each other.
struct Planner::Order {
  Planner& planner;
  Kernel& k = planner.k;
  Plan& p = planner.p;
  struct Node {  // an assignment or a process of the sweep
    Plan::Unit unit;
    std::vector<Bits> in, out, also;  // also: read, without waking it
  };
  std::vector<Node> nodes;
  uint32_t n = 0;
  const uint32_t nObj = static_cast<uint32_t>(k.objects.size());
  std::vector<std::vector<std::pair<Bits, uint32_t>>> writers;  // object -> its writers, by element
  // Who comes before whom: from node to node, and from the writers of an array to its readers over a node of the
  // array's own.
  std::vector<std::vector<uint32_t>> next;
  std::vector<uint32_t> indeg;
  std::vector<uint32_t> level;              // the longest path to it
  std::vector<uint8_t> queued;              // it is evaluated by an event of its own
  std::vector<uint32_t> todo;               // ... and what leads to it is still to be found
  std::vector<uint8_t> clocked;             // per variable: 1 a clocked process writes it, 2 somebody else
  std::vector<uint32_t> shape, at, number;  // per node: its shape; the nodes in their order; per node: its unit

  explicit Order(Planner& from) : planner(from) {}
  void run() {
    makeNodes();
    n = static_cast<uint32_t>(nodes.size());
    findWriters();
    connect();
    findLevels();
    queued.assign(next.size(), 0);
    findKeeps();
    findQueued();
    const std::vector<uint8_t> looped = inLoops();
    sortByShape();
    numberUnits();
    findLoops(looped);
    findReaders();
  }

  void makeNodes() {
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (p.swept[i]) nodes.push_back(Node{{i, false}, planner.assignReads[i], planner.assignWrites[i], {}});
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      if (p.mode[i] != Plan::Mode::Sweep) continue;
      Node n{{i, true}, {}, {}, {}};
      for (const Write& w : planner.bodies[i].writes) n.out.push_back(w.to);
      for (auto& [o, e] : planner.sense[i]) {
        bool own = false;
        for (const Bits& w : n.out) own = own || w.obj == o;
        if (own) continue;
        if (i < p.made) {  // (its first run comes with any change of the array)
          n.in.push_back(Bits{o, kAny, ~uint64_t(0)});
          continue;
        }
        // Of an array the elements it reads, if the text tells: what is made of one may make another.
        std::set<uint32_t> elems;
        for (auto& [pc, r] : planner.bodies[i].reads)
          if (r.obj == o) elems.insert(k.objects[o].count == 1 ? kAny : r.elem);
        for (const Instr& in : k.codes[k.processes[i].first].ins) {  // (not by the turns of a loop)
          auto known1 = [&](uint32_t obj, uint32_t at) {
            if (obj == o && at == kNone32) elems.insert(kAny);
          };
          if (in.op == SOp::Assign || in.op == SOp::JumpIfNot) eachRead(k, in.b, known1, [](const Expr&) {});
          if (in.op == SOp::Case) eachRead(k, in.a, known1, [](const Expr&) {});
        }
        if (elems.empty() || elems.contains(kAny)) elems = {kAny};
        for (uint32_t at : elems) n.in.push_back(Bits{o, at, ~uint64_t(0)});
      }
      for (auto& [pc, r] : planner.bodies[i].reads) {  // elements that others write, of an array that it writes, too
        if (r.elem == kAny || k.objects[r.obj].count == 1) continue;
        bool array = false, own = false;
        for (const Bits& w : n.out)
          array = array || w.obj == r.obj, own = own || (w.obj == r.obj && (w.elem == r.elem || w.elem == kAny));
        if (array && !own) n.in.push_back(Bits{r.obj, r.elem, ~uint64_t(0)});
      }
      for (auto& [pc, r] : planner.bodies[i].reads)
        if (planner.keeps[i] == Plan::Keep::Listed &&
            std::ranges::none_of(planner.sense[i], [&](const auto& s) { return s.first == r.obj; }) &&
            std::ranges::none_of(n.out, [&](const Bits& w) { return w.obj == r.obj; }))
          n.also.push_back(r), p.unnamed.resize(k.objects.size(), 0), p.unnamed[r.obj] = 1;
      nodes.push_back(std::move(n));
    }
  }

  void findWriters() {
    writers.resize(nObj);
    for (uint32_t i = 0; i < n; ++i)
      for (const Bits& w : nodes[i].out) writers[w.obj].emplace_back(w, i);
    for (auto& w : writers)
      std::sort(w.begin(), w.end(), [](const auto& x, const auto& y) {
        return x.first.elem != y.first.elem ? x.first.elem < y.first.elem : x.second < y.second;
      });
  }

  void connect() {
    next.resize(n);
    indeg.assign(n, 0);
    std::vector<uint32_t> via(nObj, kNone32);
    auto edge = [&](uint32_t from, uint32_t to) {
      next[from].push_back(to);
      ++indeg[to];
    };
    for (uint32_t i = 0; i < n; ++i)
      for (size_t a = 0; a < nodes[i].in.size() + nodes[i].also.size(); ++a) {
        const Bits& r = a < nodes[i].in.size() ? nodes[i].in[a] : nodes[i].also[a - nodes[i].in.size()];
        const auto& w = writers[r.obj];
        if (w.empty()) continue;
        if (r.elem == kAny && k.objects[r.obj].count > 1) {
          if (via[r.obj] == kNone32) {
            via[r.obj] = static_cast<uint32_t>(next.size());
            next.emplace_back(), indeg.push_back(0);
            for (auto& [bits, who] : w) edge(who, via[r.obj]);
          }
          edge(via[r.obj], i);
          continue;
        }
        auto it = std::lower_bound(w.begin(), w.end(), r.elem == kAny ? 0 : r.elem,
                                   [](const auto& x, uint32_t e) { return x.first.elem < e; });
        for (; it != w.end() && (r.elem == kAny || it->first.elem == r.elem); ++it)
          if (overlap(it->first, r) && it->second != i) edge(it->second, i);
        if (r.elem != kAny)  // ... and who writes at a variable index: they come last
          for (size_t j = w.size(); j-- > 0 && w[j].first.elem == kAny;)
            if (w[j].second != i) edge(w[j].second, i);
      }
  }

  void findLevels() {
    const uint32_t total = static_cast<uint32_t>(next.size());
    level.assign(total, 0);
    std::vector<uint32_t> ready;
    std::vector<uint8_t> done(total, 0);
    for (uint32_t i = 0; i < total; ++i)
      if (!indeg[i]) ready.push_back(i);
    uint32_t left = total, scan = 0;
    while (left) {
      if (ready.empty()) {  // a loop: its first member goes next
        while (done[scan]) ++scan;
        ready.push_back(scan);
        indeg[scan] = 0;
      }
      std::vector<uint32_t> now;
      now.swap(ready);
      for (uint32_t i : now) {
        if (done[i]) continue;
        done[i] = 1, --left;
        for (uint32_t j : next[i]) {
          if (done[j]) continue;
          level[j] = std::max(level[j], level[i] + 1);
          if (indeg[j] && --indeg[j] == 0) ready.push_back(j);
        }
      }
    }
  }

  void leads(uint32_t i) {  // an event of its own, for it and for all that leads to it
    if (!queued[i]) queued[i] = 1, todo.push_back(i);
  }

  void findClocked() {
    clocked.assign(k.objects.size(), 0);
    for (uint32_t pi = 0; pi < p.mode.size(); ++pi)
      if (p.mode[pi] == Plan::Mode::Group)
        for (const Write& w : planner.bodies[pi].writes) clocked[w.to.obj] |= 1;
    for (uint32_t c = 0; c < k.codes.size(); ++c) {
      bool own = false;
      for (uint32_t pi = 0; pi < p.mode.size(); ++pi)
        own = own || ((p.mode[pi] == Plan::Mode::Group || !Plan::runs(p.mode[pi]) || p.mode[pi] == Plan::Mode::Sweep) &&
                      k.processes[pi].first == c);
      if (own) continue;
      bool waits = false, thread = false;
      for (const Instr& in : k.codes[c].ins)
        waits = waits || in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond ||
                in.op == SOp::CallTask || in.op == SOp::Fork || (in.op == SOp::AssignNB && in.c != kNone32);
      for (uint32_t pi = 0; pi < p.mode.size(); ++pi) thread = thread || k.processes[pi].first == c;
      if (thread && !waits) continue;  // an `initial` that has written before the first clock
      for (const Instr& in : k.codes[c].ins) {
        std::vector<uint32_t> to;
        if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::AssignTemp) planner.targets(in.a, to);
        if (in.op == SOp::CallTask)
          for (uint32_t at = in.b + 1 + 2 * k.extra[in.b], j = 0; j < k.extra[at]; ++j)
            planner.targets(k.extra[at + 2 + 2 * j], to);
        for (uint32_t o : to) clocked[o] |= 2;
        if (in.op == SOp::SysTask && ((in.a & kUserSys) || in.a > static_cast<uint32_t>(Sys::Strobeh))) {
          std::vector<uint32_t> objs;
          for (uint32_t j = 0; j < k.extra[in.b]; ++j) k.collectReads(k.extra[in.b + 1 + j], objs);
          for (uint32_t o : objs) clocked[k.rep(o)] |= 2;
        }
      }
    }
  }

  // A latch that the kernels can hold: variables, of its own, that no thread writes once it has waited.
  bool ownLatch(uint32_t i) {
    for (const Bits& w : nodes[i].out) {
      if (k.objects[w.obj].count != 1 || (clocked[w.obj] & 2)) return false;
      for (auto& [bits, j] : writers[w.obj])
        if (j != i) return false;
    }
    return !nodes[i].out.empty();
  }
  bool registersAlone(uint32_t i) {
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

  // The processes that write an array of which some element is no function of the logic, but keeps its value: evaluated
  // by events, all of it.
  std::set<uint32_t> gapsOf() const {
    std::set<uint32_t> gaps;  // processes that write one
    for (uint32_t o = 0; o < nObj; ++o) {
      if (k.objects[o].count == 1 || writers[o].empty()) continue;
      uint32_t covered = 0, was = kNone32;
      bool any = false, proc = false;
      for (auto& [bits, i] : writers[o]) {
        any = any || bits.elem == kAny, proc = proc || nodes[i].unit.proc;
        if (bits.elem != kAny && bits.elem != was) ++covered, was = bits.elem;
      }
      if (!proc || any || covered == k.objects[o].count) continue;
      for (auto& [bits, i] : writers[o])
        if (nodes[i].unit.proc) gaps.insert(nodes[i].unit.id);
    }
    return gaps;
  }

  // Plan::keepOf. What leads to an observed variable is evaluated one event at a time, and what the kernels cannot
  // hold, with all that leads to it: it is no function of their state.
  void findKeeps() {
    for (uint32_t i = 0; i < n; ++i)
      for (const Bits& w : nodes[i].out)
        if (p.observed[w.obj] == 1) leads(i);  // (clocks alone: they take their edges from settled logic)
    if (std::ranges::any_of(planner.keeps, [](Keep is) { return is != Keep::Nothing; })) findClocked();
    const std::set<uint32_t> gaps = gapsOf();
    std::vector<uint8_t> byEvents(p.mode.size(), 0);
    p.keepOf.assign(p.mode.size(), Keep::Nothing);
    for (uint32_t i = 0; i < n; ++i) {
      if (!nodes[i].unit.proc) continue;
      const uint32_t id = nodes[i].unit.id;
      const Keep is = planner.keeps[id];
      if (is == Keep::Nothing && !gaps.contains(id)) continue;
      const bool registers = !gaps.contains(id) && is == Keep::Selector && registersAlone(i);
      byEvents[id] = !registers && (gaps.contains(id) || !ownLatch(i));
      p.keepOf[id] = registers            ? Keep::Selector
                     : is == Keep::Listed ? Keep::Listed
                     : byEvents[id]       ? Keep::Nothing
                                          : Keep::Latch;
      if (byEvents[id]) leads(i);
    }
    if (const char* tell = std::getenv("VERA_DIG_STATS"); tell && tell[0] == '3')
      for (uint32_t i : todo)
        std::fprintf(stderr, "vera digital: `%s` is evaluated by events: %s\n",
                     nodes[i].out.empty() ? "" : std::string(k.symText(k.objects[nodes[i].out[0].obj].name)).c_str(),
                     nodes[i].unit.proc && byEvents[nodes[i].unit.id] ? "it holds a value" : "somebody waits for it");
  }

  void findQueued() {
    std::vector<std::vector<uint32_t>> before(todo.empty() ? 0 : next.size());
    for (uint32_t i = 0; i < before.size(); ++i)
      for (uint32_t j : next[i]) before[j].push_back(i);
    while (!todo.empty()) {
      uint32_t i = todo.back();
      todo.pop_back();
      for (uint32_t j : before[i]) leads(j);
      if (i >= n) continue;
      for (const Bits& w :
           nodes[i].out)  // ... and with it the rest of the variable: a component takes it from there whole
        for (auto& [bits, j] : writers[w.obj]) leads(j);
    }
    for (uint32_t i = 0; i < n; ++i) {
      if (!nodes[i].unit.proc) continue;
      Keep& is = p.keepOf[nodes[i].unit.id];
      if (queued[i] && is != Keep::Listed) is = Keep::Nothing;
      if (is != Keep::Listed) continue;
      p.naming.resize(nObj, 0);
      for (const auto& [o, edge1] : planner.sense[nodes[i].unit.id]) p.naming[o] = 1;
    }
  }

  // The nodes of the graph from which some way leads back (Tarjan's components, without recursion).
  std::vector<uint8_t> inLoops() const {
    const uint32_t n = static_cast<uint32_t>(next.size());
    std::vector<uint8_t> in(n, 0), on(n, 0);
    std::vector<uint32_t> seen(n, 0), low(n, 0), stack;
    std::vector<std::pair<uint32_t, size_t>> path;
    uint32_t count = 0;
    for (uint32_t root = 0; root < n; ++root) {
      if (seen[root]) continue;
      auto enter = [&](uint32_t v) {
        seen[v] = low[v] = ++count, on[v] = 1, stack.push_back(v), path.emplace_back(v, 0);
      };
      enter(root);
      while (!path.empty()) {
        const uint32_t v = path.back().first;
        if (path.back().second < next[v].size()) {
          const uint32_t w = next[v][path.back().second++];
          if (!seen[w])
            enter(w);
          else if (on[w])
            low[v] = std::min(low[v], seen[w]);
          continue;
        }
        path.pop_back();
        if (!path.empty()) low[path.back().first] = std::min(low[path.back().first], low[v]);
        if (low[v] != seen[v]) continue;
        const bool more = stack.back() != v;
        for (uint32_t w = n; w != v;) w = stack.back(), stack.pop_back(), on[w] = 0, in[w] = more;
      }
    }
    return in;
  }

  void sortByShape() {
    Canon c(k, false);
    std::unordered_map<std::string, uint32_t> shapes;
    shape.resize(n);
    at.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
      at[i] = i;
      if (nodes[i].in.empty() && !nodes[i].unit.proc) {
        shape[i] = kNone32, level[i] = 0, queued[i] = 1;
        continue;
      }
      c.clear();
      if (nodes[i].unit.proc) {
        c.key.push_back('P');
        c.code(k.processes[nodes[i].unit.id].first);
      } else {
        const ContAssign& a = k.assigns[nodes[i].unit.id];
        c.key.push_back('A');
        c.expr(a.expr);
        c.u32(k.lvals[a.lval].width);
        for (uint32_t d : a.drivers)
          c.obj(k.drivers[d].obj), c.u32(static_cast<uint32_t>(k.drivers[d].lo)), c.u32(k.drivers[d].width);
      }
      shape[i] = shapes.try_emplace(c.key, i).first->second;
    }
    std::sort(at.begin(), at.end(), [&](uint32_t x, uint32_t y) {
      if ((shape[x] == kNone32) != (shape[y] == kNone32)) return shape[x] == kNone32;  // constants first
      if (queued[x] != queued[y]) return queued[x] > queued[y];
      if (queued[x]) return x < y;  // in the order they were bound
      if (level[x] != level[y]) return level[x] < level[y];
      return shape[x] != shape[y] ? shape[x] < shape[y] : x < y;
    });
  }

  void queuedEnd() {  // the units with an event each: up to a multiple of 64
    while (p.units.size() % 64) p.units.push_back({});
    p.queuedUnits = static_cast<uint32_t>(p.units.size());
  }

  void numberUnits() {
    number.resize(n);
    p.placeOf.assign(k.processes.size(), kNone32);
    bool head = true;
    for (uint32_t i = 0; i < n;) {
      uint32_t j = i;
      while (j < n && shape[at[j]] == shape[at[i]] && (queued[at[i]] || level[at[j]] == level[at[i]]) &&
             queued[at[j]] == queued[at[i]])
        ++j;
      if (head && !queued[at[i]]) {
        queuedEnd();
        head = false;
      }
      if (j - i >= 8)
        while (p.units.size() % 64) p.units.push_back({});
      p.batches.push_back(Plan::Batch{static_cast<uint32_t>(p.units.size()), j - i, shape[at[i]] == kNone32});
      for (; i < j; ++i) {
        number[at[i]] = static_cast<uint32_t>(p.units.size());
        if (nodes[at[i]].unit.proc) p.placeOf[nodes[at[i]].unit.id] = number[at[i]];
        p.units.push_back(nodes[at[i]].unit);
      }
    }
    if (head) queuedEnd();
  }

  void findLoops(const std::vector<uint8_t>& looped) {
    p.loops.assign(p.units.size(), 0);
    for (uint32_t i = 0; i < n; ++i) {
      bool own = false;  // an assignment that reads what it drives
      if (!nodes[i].unit.proc)
        for (const Bits& w : nodes[i].out)
          for (const Bits& r : nodes[i].in)
            own = own || (w.obj == r.obj && (r.elem == kAny || w.elem == r.elem) && overlap(w, r));
      p.loops[number[i]] = looped[i] || own;
    }
  }

  // Who reads: Plan::objFan, cellFan.
  void findReaders() {
    uint32_t rows = 0;
    p.cellBase.assign(nObj, kNone32);
    auto perCell = [&](const Bits& r) {
      return r.elem != kAny && k.objects[r.obj].count > 1;
    };
    for (const Node& x : nodes)
      for (const Bits& r : x.in)
        if (perCell(r) && p.cellBase[r.obj] == kNone32) p.cellBase[r.obj] = rows, rows += k.objects[r.obj].count;
    p.objFan.start.assign(nObj + 1, 0), p.cellFan.start.assign(size_t(rows) + 1, 0);
    std::vector<std::pair<uint32_t, Plan::Fan>> byObj, byCell;
    for (uint32_t i = 0; i < n; ++i) {
      std::vector<Bits> in = nodes[i].in;  // one entry per (object, element)
      std::sort(in.begin(), in.end(),
                [](const Bits& x, const Bits& y) { return x.obj != y.obj ? x.obj < y.obj : x.elem < y.elem; });
      for (size_t a = 0; a < in.size();) {
        Bits r = in[a];
        for (++a; a < in.size() && in[a].obj == r.obj && in[a].elem == r.elem; ++a) r.mask |= in[a].mask;
        if (perCell(r))
          byCell.push_back({p.cellBase[r.obj] + r.elem, {number[i], r.mask}});
        else
          byObj.push_back({r.obj, {number[i], r.mask}});
      }
    }
    auto pack = [](std::vector<std::pair<uint32_t, Plan::Fan>>& in, Rows<Plan::Fan>& out) {
      std::stable_sort(in.begin(), in.end(), [](const auto& x, const auto& y) {
        return x.first != y.first ? x.first < y.first : x.second.unit < y.second.unit;
      });
      for (auto& [row, f] : in) ++out.start[row + 1], out.list.push_back(f);
      for (size_t i = 1; i < out.start.size(); ++i) out.start[i] += out.start[i - 1];
    };
    pack(byObj, p.objFan);
    pack(byCell, p.cellFan);
  }
};
void Planner::order() {
  Order(*this).run();
}

void Planner::groups() {
  using List =
      std::pair<std::vector<std::pair<uint32_t, uint8_t>>, uint64_t>;  // the edges, and the delay of what they write
  std::map<List, uint32_t> byList;
  std::vector<std::vector<std::vector<uint32_t>>> members;  // group -> shape -> processes
  std::vector<std::unordered_map<std::string, uint32_t>> shapes;
  std::vector<const List*> lists;
  std::map<List, std::vector<uint32_t>> alone;
  std::vector<std::vector<uint32_t>> turn1;  // ... that write a variable of another one: as they stand in the text
  std::vector<uint8_t> turns(p.mode.size(), 0);
  {
    std::vector<uint32_t> writer(k.objects.size(), kNone32);
    std::map<uint32_t, std::vector<std::pair<uint32_t, Bits>>> writers;  // of what more than one writes
    auto each = [&](auto&& fn) {
      for (uint32_t i = 0; i < p.mode.size(); ++i)
        for (const Write& w : bodies[i].writes)
          if (p.mode[i] == Plan::Mode::Group && w.nba) fn(i, w);
    };
    each([&](uint32_t i, const Write& w) {
      if (uint32_t& by = writer[w.to.obj]; by == kNone32)
        by = i;
      else if (by != i)
        writers[w.to.obj];
    });
    if (!writers.empty())
      each([&](uint32_t i, const Write& w) {
        if (auto it = writers.find(w.to.obj); it != writers.end()) it->second.emplace_back(i, w.to);
      });
    for (auto& [o, ws] : writers)
      for (size_t a = 0; a < ws.size(); ++a)
        for (size_t b = a + 1; b < ws.size() && ws[a].first != ws.back().first; ++b)
          if (ws[a].first != ws[b].first && overlap(ws[a].second, ws[b].second))
            turns[ws[a].first] = turns[ws[b].first] = 1;
  }
  std::vector<std::vector<uint32_t>>
      say;  // group -> the processes that print: after the others, as they stand in the text
  Canon c(k, false);
  auto it = byList.end();
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    if (p.mode[i] == Plan::Mode::Exact) p.placeOf[i] = static_cast<uint32_t>(p.exact.size()), p.exact.push_back(i);
    if (p.mode[i] != Plan::Mode::Group) continue;
    bool isNew = false;
    if (it == byList.end() || it->first.first != sense[i] ||
        it->first.second != bodies[i].delay)  // (most have the list of the one before)
      std::tie(it, isNew) = byList.try_emplace({sense[i], bodies[i].delay}, static_cast<uint32_t>(members.size()));
    if (isNew) members.emplace_back(), shapes.emplace_back(), lists.push_back(&it->first);
    bool observed = false;  // its writes wake somebody: in the order of the processes, so not in a batch
    for (const Write& w : bodies[i].writes) observed = observed || p.observed[w.to.obj] == 1;
    if (observed) {
      alone[it->first].push_back(i);
      continue;
    }
    if (turns[i]) {
      turn1.resize(members.size());
      turn1[it->second].push_back(i);
      continue;
    }
    if (bodies[i].says) {
      say.resize(members.size());
      say[it->second].push_back(i);
      continue;
    }
    c.clear();
    c.code(k.processes[i].first);
    auto [s, newShape] = shapes[it->second].try_emplace(c.key, static_cast<uint32_t>(members[it->second].size()));
    if (newShape) members[it->second].emplace_back();
    members[it->second][s->second].push_back(i);
  }
  std::vector<uint8_t> byPlan(k.objects.size(), 0);  // written by a process or an assignment of the plan
  for (uint32_t i = 0; i < p.mode.size(); ++i)
    if (p.mode[i] == Plan::Mode::Group || p.mode[i] == Plan::Mode::Sweep)
      for (const Write& w : bodies[i].writes) byPlan[w.to.obj] = 1;
  for (uint32_t i = 0; i < k.assigns.size(); ++i)
    for (const Bits& w : assignWrites[i]) byPlan[w.obj] = 1;
  std::vector<std::pair<uint32_t, Plan::Sense>> all;
  std::vector<uint32_t> turn(members.size());
  for (uint32_t g = 0; g < turn.size(); ++g) turn[g] = g;
  const auto batchesOf = [&](uint32_t g) {
    std::vector<std::vector<uint32_t>> batches;
    for (uint32_t m : alone[*lists[g]]) batches.push_back({m});
    batches.insert(batches.end(), members[g].begin(), members[g].end());
    if (g < turn1.size())
      for (uint32_t m : turn1[g]) batches.push_back({m});
    if (g < say.size())
      for (uint32_t m : say[g]) batches.push_back({m});
    return batches;
  };
  // The kernels wake the groups of the design's own clocks by their numbers, the event queue as the clocks change
  // (Kernel::fire): registers as they are written, then the logic as it is swept. So that is the order of the numbers,
  // behind the groups that others wake. (Of a group with several clocks of that kind the first one counts.)
  std::vector<uint32_t> swept(k.objects.size(), kNone32);
  for (uint32_t u = static_cast<uint32_t>(p.units.size()); u-- > 0;)
    if (const Plan::Unit& un = p.units[u]; un.id != kNone32) {
      if (un.proc)
        for (const Write& w : bodies[un.id].writes) swept[w.to.obj] = u;
      else
        for (const Bits& w : assignWrites[un.id]) swept[w.obj] = u;
    }
  // Who writes a divider may be woken by another one itself: each pass settles one stage more, and there are no more stages than groups.
  std::vector<uint32_t> was;
  for (size_t stages = 0; stages < members.size() && was != turn; ++stages) {
    was = turn;
    std::vector<uint32_t> written(k.objects.size(), kNone32);
    uint32_t place = 0;
    for (uint32_t g : turn)
      for (const std::vector<uint32_t>& ms : batchesOf(g))
        for (uint32_t m : ms) {
          for (const Write& w : bodies[m].writes) written[w.to.obj] = std::min(written[w.to.obj], place);
          ++place;
        }
    std::vector<std::pair<uint32_t, uint32_t>> when(turn.size());  // 0: others wake it; 1, its writer; 2, its unit
    for (uint32_t g = 0; g < when.size(); ++g) {
      std::pair<uint32_t, uint32_t> first{3, 0};
      for (const auto& [o, e] : lists[g]->first)
        if (written[o] != kNone32)
          first = std::min(first, {1, written[o]});
        else if (swept[o] != kNone32)
          first = std::min(first, {2, swept[o]});
      if (first.first != 3) when[g] = first;
    }
    std::ranges::stable_sort(turn, {}, [&](uint32_t g) { return when[g]; });
  }
  if (turn.size() > 32)  // those that only clocks of the design's own wake come last (Plan::bitOf)
    std::stable_partition(turn.begin(), turn.end(), [&](uint32_t g) {
      return std::ranges::any_of(lists[g]->first, [&](const auto& s) { return !byPlan[s.first]; });
    });
  for (uint32_t at = 0; at < turn.size(); ++at) {
    const uint32_t g = turn[at];
    Plan::Group gr;
    gr.delay = lists[g]->second;
    const std::vector<std::vector<uint32_t>> batches = batchesOf(g);
    size_t lone = alone[*lists[g]].size();
    for (const std::vector<uint32_t>& ms : batches) {
      gr.batches.push_back(
          Plan::Batch{static_cast<uint32_t>(p.members.size()), static_cast<uint32_t>(ms.size()), false, lone != 0});
      if (lone) --lone;
      for (uint32_t m : ms) p.placeOf[m] = static_cast<uint32_t>(p.members.size()), p.members.push_back(m);
    }
    p.groups.push_back(std::move(gr));
    for (auto& [o, e] : lists[g]->first) {
      all.push_back({o, {at, e}});
      p.groups.back().derived = p.groups.back().derived || byPlan[o];
    }
  }
  for (uint32_t x = 0; x < p.exact.size(); ++x)
    for (auto& [o, e] : sense[p.exact[x]]) all.push_back({o, {static_cast<uint32_t>(p.groups.size()) + x, e}});
  std::stable_sort(all.begin(), all.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
  p.senses.start.assign(k.objects.size() + 1, 0);
  for (auto& [o, s] : all) ++p.senses.start[o + 1], p.senses.list.push_back(s);
  for (size_t i = 1; i < p.senses.start.size(); ++i) p.senses.start[i] += p.senses.start[i - 1];
}

}  // namespace vams::dig::planning
