// User-defined primitives (IEEE 1364-2005 clause 8) without a delay, for the static schedule (dig/plan.h): the cells of
// a netlist become what a designer would have written for them, exactly as sim::UdpTable has it for every value, x
// included:
//
//   * a combinational one an assignment of nested `?:` (whose rule for an unknown selector, 5.1.13, is that of most
//   tables), or else
//     an `always @(inputs)` of tests;
//   * a sequential one whose state goes by levels alone, a latch: `always @(inputs)`;
//   * one with edges: `always @(posedge clk or negedge clear ...) q <= ...` on the inputs whose changes can alter the
//   state, each with
//     the edges that do. What such an input was before is a register that all primitives on that net share, written
//     with `<=`. Of the other inputs only the value counts, and it is that of the moment at which the process runs.
//     (Tables say what the data does while the clock is x: no matter where that never comes after time 0.)
//
// The tests are a decision diagram: the table is worked out for all values of the variables, and equal parts are one.
#include <algorithm>
#include <array>
#include <map>
#include <numeric>
#include <optional>
#include <ranges>

#include "vams/dig/rewrite.h"
#include "vams/dig/kernel.h"
#include "vams/dig/operands.h"

namespace vams::dig {
namespace {

constexpr uint32_t kMostValues = 200000;  // 3 ^ variables of a diagram
constexpr std::array<Bit, 3> kBits{Bit::Zero, Bit::One, Bit::X};
uint32_t digit(Bit b) {
  return b == Bit::Zero ? 0 : b == Bit::One ? 1 : 2;
}

struct Diagram {
  // Results: 0, 1, x; keep: the state stays; value + v: that of variable v. From kNode on: nodes.
  static constexpr uint32_t kKeep = 3, kValue = 4, kNode = 1000;
  struct Node {
    uint32_t var;
    std::array<uint32_t, 3> to;
  };
  std::vector<Node> nodes;  // a node before those that lead to it
  uint32_t top = 0;

  // `table`: a result (0, 1, 2) for every value, variable 0 the most significant digit; `state`: the last variable is
  // the state.
  Diagram(uint32_t vars, std::vector<uint32_t> table, bool state) {
    for (uint32_t v = vars; v-- > 0;) {
      std::map<std::array<uint32_t, 3>, uint32_t> have;
      std::vector<uint32_t> up(table.size() / 3);
      for (size_t i = 0; i < up.size(); ++i) {
        const std::array<uint32_t, 3> to{table[3 * i], table[3 * i + 1], table[3 * i + 2]};
        if (to[0] == to[1] && to[1] == to[2]) {
          up[i] = to[0];
        } else if (to == std::array<uint32_t, 3>{0, 1, 2}) {
          up[i] = state && v + 1 == vars ? kKeep : kValue + v;
        } else {
          auto [it, isNew] = have.try_emplace(to, static_cast<uint32_t>(kNode + nodes.size()));
          if (isNew) nodes.push_back({v, to});
          up[i] = it->second;
        }
      }
      table = std::move(up);
    }
    top = table[0];
  }
};

struct Lowering {
  Kernel& k;
  Rewriter& w;
  std::vector<uint8_t> moves;           // per object: something may change it after time 0
  std::map<uint32_t, uint32_t> before;  // net or variable -> the register with what it was
  struct Clocked {                      // of one table
    std::vector<uint8_t> edges;         // per input: 1 posedge, 2 negedge, 3 both; 0: only its value counts
    bool levels = false;                // the state is a function of the inputs and the state: no edge counts
    bool good = false;
  };
  std::map<std::pair<uint32_t, uint32_t>, Clocked> clocked;  // (table, inputs that are never x) -> ...

  Bit next(const sim::UdpTable& t, const std::vector<Bit>& in, Bit state, int at, Bit from) const {
    return t.evalSeq(in, state, at, from);
  }

  // Whether a variable or net has no x or z any more once time 0 is over: a clock that a bench drives, a reset, and
  // gates between them.
  std::map<uint32_t, bool> known;
  std::vector<std::vector<uint32_t>>
      values;  // per variable: the expressions that are assigned to it (one kNone32: something else writes it, too)
  std::vector<uint8_t> begun;  // per variable: an `initial` gives it a value before it waits
  void findValues() {
    values.assign(k.objects.size(), {}), begun.assign(k.objects.size(), 0);
    std::vector<uint8_t> starts(k.codes.size(), 0);
    for (uint32_t i = 0; i < k.processes.size(); ++i)
      starts[k.processes[i].first] = !(i < k.processIsAlways.size() && k.processIsAlways[i]);
    for (uint32_t c = 0; c < k.codes.size(); ++c) {
      bool first = starts[c];
      for (const Instr& in : k.codes[c].ins) {
        first = first && (in.op == SOp::Assign || in.op == SOp::SysTask);
        std::vector<uint32_t> objs;
        if (in.op == SOp::Assign || in.op == SOp::AssignNB) {
          const LVal& l = k.lvals[in.a];
          if (l.op == LOp::Whole && l.obj != kNone32) {
            values[k.rep(l.obj)].push_back(in.b), begun[k.rep(l.obj)] |= first;
            continue;
          }
          w.lvalObjs(in.a, objs);
        } else if (writesTo(in.op)) {
          w.lvalObjs(in.a, objs);
        } else if (in.op == SOp::SysTask) {
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
        } else if (in.op == SOp::CallTask) {
          for (uint32_t at = in.b + 1 + 2 * k.extra[in.b], i = 0; i < k.extra[at]; ++i)
            w.lvalObjs(k.extra[at + 2 + 2 * i], objs);
        }
        for (uint32_t o : objs) values[k.rep(o)].push_back(kNone32);
      }
    }
    for (const elab::Routine& r : k.routines)
      for (uint32_t p : r.ports) values[k.rep(p)].push_back(kNone32);
    for (const Expr& e : k.exprs)  // (`$random(seed)`)
      if (e.op == EOp::SysCall)
        for (uint32_t i = 0; i < k.extra[e.b]; ++i)
          if (const Expr& a = k.exprs[k.extra[e.b + 1 + i]];
              a.op == EOp::Read && static_cast<Sys>(e.a) != Sys::Signed && static_cast<Sys>(e.a) != Sys::Unsigned)
            values[k.rep(a.a)].push_back(kNone32);
  }
  bool isKnown(uint32_t expr) {
    if (expr == kNone32) return false;
    const Expr& e = k.exprs[expr];
    switch (e.op) {
      case EOp::Const: return !k.consts[e.a].hasUnknown();
      case EOp::Read: return isKnownObject(k.rep(e.a));
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedOr:
      case EOp::RedXor:
      case EOp::Resize: return isKnown(e.a);
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::LogAnd:
      case EOp::LogOr: return isKnown(e.a) && isKnown(e.b);
      case EOp::Cond: return isKnown(e.a) && isKnown(e.b) && isKnown(e.c);
      default: return false;
    }
  }
  bool isKnownObject(uint32_t o) {
    if (!k.closed) return false;
    if (values.empty()) {
      findValues();
      for (uint32_t i = 0; i < k.assigns.size(); ++i)
        for (uint32_t x : k.assigns[i].drivers) drivenBy[x] = {false, i};
      for (uint32_t i = 0; i < k.gates.size(); ++i)
        for (uint32_t x : k.gates[i].outDrivers) drivenBy[x] = {true, i};
    }
    if (o >= values.size() || !k.objects[o].dims.empty() || (o < k.objSwitches.size() && !k.objSwitches[o].empty()))
      return false;
    auto [it, isNew] = known.try_emplace(o, true);  // (true while it is looked at: `clk = ~clk` keeps it)
    if (!isNew) return it->second;
    bool good = true;
    if (k.objects[o].kind == ObjKind::Var) {
      good = begun[o] && std::ranges::all_of(values[o], [&](uint32_t e) { return isKnown(e); });
    } else {
      const std::vector<uint32_t> none, ds = o < k.objDrivers.size() ? k.objDrivers[o] : none;
      auto by = drivenBy.end();
      if (ds.size() == 1 && k.drivers[ds[0]].width == k.objects[o].width) by = drivenBy.find(ds[0]);
      good = by != drivenBy.end();
      if (good && by->second.first) {  // a gate
        const Gate& g = k.gates[by->second.second];
        good = g.kind <= GateKind::Not && !g.delays &&
               std::ranges::all_of(g.inputs, [&](uint32_t e) { return isKnown(e); });
      } else if (good) {
        const ContAssign& a = k.assigns[by->second.second];
        good = !a.collapsed && !a.delays && a.drivers.size() == 1 && isKnown(a.expr);
      }
    }
    if (!good) {  // what was found on the strength of it goes too
      known.clear();
      for (uint32_t x : unknown) known[x] = false;
      unknown.push_back(o);
    }
    return known[o] = good;
  }
  std::vector<uint32_t> unknown;
  std::map<uint32_t, std::pair<bool, uint32_t>> drivenBy;  // driver -> (a gate, which) or (an assignment, which)

  // Which changes matter: tried for every value of the others and of the state. `sure`: the inputs that are never x.
  const Clocked& look(uint32_t udp, uint32_t sure) {
    auto [it, isNew] = clocked.try_emplace({udp, sure});
    Clocked& c = it->second;
    if (!isNew) return c;
    const sim::UdpTable& t = k.udps[udp].table;
    const uint32_t n = t.inputs();
    c.edges.assign(n, 0);
    uint32_t all = 3;
    for (uint32_t i = 0; i < n; ++i)
      if ((all *= 3) > kMostValues) return c;
    c.levels = true;
    std::vector<Bit> in(n);
    auto unpack = [&](uint32_t v) {
      for (uint32_t i = 0; i < n; ++i, v /= 3) in[i] = kBits[v % 3];
    };
    auto isSure = [&] {
      return std::ranges::none_of(std::views::iota(0u, n),
                                  [&](uint32_t i) { return sure >> i & 1 && in[i] == Bit::X; });
    };
    for (uint32_t v = 0; v < all; ++v) {
      const Bit state = kBits[v % 3];
      unpack(v / 3);
      if (!isSure()) continue;
      Bit any = Bit::Z;
      for (uint32_t i = 0; i < n; ++i)
        for (Bit from : kBits) {
          if (from == in[i] || (from == Bit::X && sure >> i & 1)) continue;
          const Bit to = next(t, in, state, static_cast<int>(i), from);
          c.levels = c.levels && (any == Bit::Z || any == to), any = to;
        }
      // ... and it stays there.
      if (c.levels && any != Bit::Z) {
        const Bit again = next(t, in, any, 0, in[0] == Bit::One ? Bit::Zero : Bit::One);
        c.levels = again == any;
      }
    }
    // The edges: those that alter the state, from any situation that can come up (one input after the other, from x).
    // While its clear is on a flip-flop is 0: a table that says so for every change then does not make the data's
    // count.
    std::vector<uint8_t> met(all, 0);
    std::vector<uint32_t> todo{all - 1};
    met[all - 1] = 1;
    while (!todo.empty()) {
      const uint32_t v = todo.back();
      todo.pop_back();
      const Bit state = kBits[v % 3];
      unpack(v / 3);
      const bool counts = isSure();
      for (uint32_t i = 0, at = 3; i < n; ++i, at *= 3) {
        const Bit was = in[i];
        const uint32_t digit1 = v / at % 3;
        for (uint32_t b = 0; b < 3; ++b) {
          if (b == digit1 || (b == 2 && sure >> i & 1)) continue;
          in[i] = kBits[b];
          const Bit to = next(t, in, state, static_cast<int>(i), was);
          if (counts && to != state) c.edges[i] |= was == Bit::Zero || kBits[b] == Bit::One ? 1 : 2;
          if (const uint32_t w1 = v + b * at - digit1 * at + digit(to) - v % 3; !std::exchange(met[w1], 1))
            todo.push_back(w1);
        }
        in[i] = was;
      }
    }
    c.good = true;
    return c;
  }

  // ---- what never changes once the run has begun ----
  void findMoves() {
    moves.assign(k.objects.size(), 0);
    std::vector<uint8_t> early(k.codes.size(), 0);  // an `initial` that never waits
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      const std::vector<Instr>& ins = k.codes[k.processes[i].first].ins;
      early[k.processes[i].first] =
          !(i < k.processIsAlways.size() && k.processIsAlways[i]) && std::ranges::none_of(ins, [&](const Instr& in) {
            return in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::Fork ||
                   in.op == SOp::CallTask || in.op == SOp::Eval || (in.op == SOp::AssignNB && in.c != kNone32) ||
                   in.op == SOp::Force || in.op == SOp::ProcAssign;
          });
    }
    std::vector<uint32_t> objs;
    for (uint32_t c = 0; c < k.codes.size(); ++c) {
      if (early[c]) continue;
      w.eachExpr(k.codes[c], [](uint32_t) {}, [&](uint32_t l) { w.lvalObjs(l, objs); });
      for (const Instr& in : k.codes[c].ins)
        if (in.op == SOp::SysTask)
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
    }
    for (const elab::Routine& r : k.routines)
      for (uint32_t p : r.ports) objs.push_back(p);
    for (const TimingCheckRt& t : k.timingChecks)  // a violation turns its notifier
      if (t.notifier != kNone32) w.lvalObjs(t.notifier, objs);
    std::vector<uint8_t> own(k.drivers.size(), 0);
    for (const ContAssign& a : k.assigns)
      for (uint32_t d : a.drivers) own[d] = 1;
    for (uint32_t d = 0; d < k.drivers.size(); ++d)
      if (!own[d] && k.drivers[d].obj != kNone32) objs.push_back(k.drivers[d].obj);
    for (uint32_t o = 0; o < k.objSwitches.size(); ++o)
      if (!k.objSwitches[o].empty()) objs.push_back(o);
    for (uint32_t o : objs) moves[k.rep(o)] = 1;
    for (bool again = true; again;) {
      again = false;
      for (const ContAssign& a : k.assigns) {
        if (a.collapsed || !moving(a.expr)) continue;
        for (uint32_t d : a.drivers)
          if (const uint32_t o = k.drivers[d].obj; o != kNone32 && !std::exchange(moves[k.rep(o)], 1)) again = true;
      }
    }
  }
  bool moving(uint32_t expr) const {
    std::vector<uint32_t> objs;
    k.collectReads(expr, objs);
    return !objs.empty() && (!k.closed || std::ranges::any_of(objs, [&](uint32_t o) {
      return k.rep(o) >= moves.size() || moves[k.rep(o)];
    }));
  }

  // ---- whether a clocked primitive may be a process ----
  // The primitive gives its output the new value at once, the process with the `<=` of the moment. That is the same
  // unless something in between can tell: `#0` goes on before any `<=`, and what an output wakes takes the old values
  // of what a `<=` writes. So the outputs are followed as far as they come without a delay. And a latch that they pass must not be closed
  // by such a `<=` (latchesCloseLate).
  // Who reads an object among the processes: logic (it runs on every change of what it reads), others.
  struct Readers {
    bool wakes = false, reads = false;  // a process that is not logic waits for it; ... reads it
    std::vector<uint32_t> logic;        // the code of each
  };
  std::vector<Readers> readers;  // per object
  std::vector<uint8_t> met;      // per object: an output comes as far
  std::vector<uint32_t> todo;
  void meet(uint32_t o) {
    if (o != kNone32 && !std::exchange(met[k.rep(o)], 1)) todo.push_back(k.rep(o));
  }
  void meetDrivers(const std::vector<uint32_t>& drivers) {
    for (uint32_t d : drivers) meet(k.drivers[d].obj);
  }

  // The value of a delay's expression, where a variable has one value all the time.
  std::optional<double> alwaysIs(uint32_t expr, int depth = 0) {
    const Expr& e = k.exprs[expr];
    if (e.op == EOp::Const && !k.consts[e.a].hasUnknown()) return lv::toReal(k.consts[e.a], e.isSigned());
    if (e.op == EOp::RealConst) return k.realConsts[e.a];
    if (e.op == EOp::Read && k.objects[k.rep(e.a)].kind == ObjKind::Var && depth < 8) {
      if (values.empty()) findValues();
      const uint32_t o = k.rep(e.a);
      if (k.closed && k.objects[o].dims.empty() && begun[o] && values[o].size() == 1 && values[o][0] != kNone32)
        return alwaysIs(values[o][0], depth + 1);
    }
    if (e.op == EOp::ToReal || (e.op == EOp::Resize && e.width >= k.exprs[e.a].width)) return alwaysIs(e.a, depth);
    if (e.isReal() && (e.op == EOp::Mul || e.op == EOp::Div)) {
      const std::optional<double> x = alwaysIs(e.a, depth), y = alwaysIs(e.b, depth);
      if (x && y) return e.op == EOp::Mul ? *x * *y : *x / *y;
    }
    return std::nullopt;
  }
  bool mayBeZero(uint32_t delay, uint32_t scope) {
    const std::optional<double> d = alwaysIs(delay);
    return !d || !k.delayTicks(*d, scope);
  }
  bool delayed(const ContAssign& a) {
    if (k.pathDelayed(a))
      return std::ranges::all_of(k.portPaths.at(a.pathOut),
                                 [&](uint32_t id) { return std::ranges::all_of(k.paths[id].delay, std::identity{}); });
    return a.delays && std::none_of(a.delay, a.delay + a.delays, [&](uint32_t d) { return mayBeZero(d, a.scope); });
  }

  void findReaders(uint32_t code) {
    const Code& c = k.codes[code];
    std::vector<uint32_t> reads, writes, waits;
    w.eachExpr(c, [&](uint32_t e) { k.collectReads(e, reads); }, [&](uint32_t l) { w.lvalObjs(l, writes); });
    bool logic = !c.ins.empty() && c.ins[0].op == SOp::WaitEvent;
    for (size_t pc = 0; pc < c.ins.size(); ++pc) {
      if (c.ins[pc].op == SOp::WaitCond) k.collectReads(c.ins[pc].b, waits);
      if (c.ins[pc].op != SOp::WaitEvent) continue;
      const EventControl& ec = k.eventControls[c.ins[pc].a];
      logic = logic && !pc && std::ranges::none_of(ec.items, [](const EventItem& i) { return i.edge & 3; });
      for (const std::vector<uint32_t>& d : ec.deps) waits.insert(waits.end(), d.begin(), d.end());
    }
    for (std::vector<uint32_t>* v : {&reads, &writes, &waits}) {
      for (uint32_t& o : *v) o = k.rep(o);
      std::ranges::sort(*v);
    }
    logic = logic && std::ranges::all_of(reads, [&](uint32_t o) {
              return std::ranges::binary_search(waits, o) || std::ranges::binary_search(writes, o);
            });
    for (uint32_t o : waits)
      if (logic)
        readers[o].logic.push_back(code);
      else
        readers[o].wakes = true;
    for (uint32_t o : reads) readers[o].reads |= !logic;
  }
  // Whether a primitive that reads `o` can tell (`any`: whoever samples it can); it passes a change on, or not.
  bool gateTells(const Gate& g, uint32_t o, bool any) {
    if (g.kind == GateKind::Udp && k.udps[g.udp].table.sequential()) {
      const Clocked& c = look(g.udp, 0);
      for (uint32_t i = 0; i < g.inputs.size(); ++i) {
        std::vector<uint32_t> objs;
        k.collectReads(g.inputs[i], objs);
        if ((any || !c.good || (c.edges[i] && !c.levels)) &&
            std::ranges::any_of(objs, [&](uint32_t x) { return k.rep(x) == o; }))
          return true;
      }
      if (!c.levels) return false;
    }
    if (!g.delays || std::any_of(g.delay, g.delay + g.delays, [&](uint32_t d) { return mayBeZero(d, g.scope); }))
      meetDrivers(g.outDrivers);
    return false;
  }
  bool someoneTells(uint32_t o, bool any) {
    const Readers& r = readers[o];
    if (r.wakes || (any && r.reads) || (o < k.objSwitches.size() && !k.objSwitches[o].empty())) return true;
    for (uint32_t code : r.logic) {
      std::vector<uint32_t> writes;
      w.eachExpr(k.codes[code], [](uint32_t) {}, [&](uint32_t l) { w.lvalObjs(l, writes); });
      for (uint32_t x : writes) meet(x);
    }
    if (o >= k.watchers.size()) return false;
    for (const Watch& x : k.watchers[o]) {
      if (x.kind == Watch::Switch || x.kind == Watch::Pla) return true;
      if (x.kind == Watch::Gate && gateTells(k.gates[x.id], o, any)) return true;
      if (x.kind == Watch::Assign && !delayed(k.assigns[x.id])) meetDrivers(k.assigns[x.id].drivers);
    }
    return false;
  }

  // Asked once, of all clocked primitives: with some of them processes and some not, one would take what the other has
  // written already.
  std::optional<bool> fits;
  bool clockedFit() {
    if (!fits) fits = !someoneTells();
    return *fits;
  }
  bool someoneTells() {
    bool later = false, zero = false;  // some `<=`; some `#` that may be `#0`
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins) {
        later = later || in.op == SOp::AssignNB;
        zero = zero || (in.op == SOp::Delay && mayBeZero(in.b, in.scope));
      }
    if (!later && !zero) return false;
    if (later && latchesCloseLate(
                     k, w,
                     [&](const Gate& g) {
                       return g.kind == GateKind::Udp && k.udps[g.udp].table.sequential() && !g.delays &&
                              !look(g.udp, 0).levels;
                     },
                     [&](const ContAssign& a) { return delayed(a); },
                     [&](const Gate& g) {
                       return g.delays && std::none_of(g.delay, g.delay + g.delays,
                                                       [&](uint32_t d) { return mayBeZero(d, g.scope); });
                     }))
      return true;
    met.assign(k.objects.size(), 0), readers.assign(k.objects.size(), {});
    for (const auto& [code, scope] : k.processes) findReaders(code);
    for (const Gate& g : k.gates)
      if (g.kind == GateKind::Udp && k.udps[g.udp].table.sequential() && !g.delays && !look(g.udp, 0).levels)
        meetDrivers(g.outDrivers);
    while (!todo.empty()) {
      const uint32_t o = todo.back();
      todo.pop_back();
      if (someoneTells(o, zero)) return true;
    }
    return false;
  }

  // ---- new text ----
  uint32_t expr(EOp op, uint32_t a, uint32_t b, uint32_t c, uint32_t node) {
    Expr e;
    e.op = op, e.width = 1, e.a = a, e.b = b, e.c = c, e.node = node;
    return w.add(e);
  }
  uint32_t bit(Bit b) { return w.constant(LogicVec::filled(1, b)); }
  uint32_t plain(uint32_t e, uint32_t node) {
    return expr(EOp::BitNot, expr(EOp::BitNot, e, 0, 0, node), 0, 0, node);
  }  // z reads as x
  // An assignment `target = value`, by the drivers that the primitive had or by one of its own.
  void assign(uint32_t lval, uint32_t value, uint32_t driver, uint32_t scope, uint32_t node) {
    ContAssign a;
    a.lval = lval, a.expr = value, a.scope = scope, a.node = node;
    a.drivers.push_back(driver);
    const uint32_t id = static_cast<uint32_t>(k.assigns.size());
    k.assigns.push_back(std::move(a));
    std::vector<uint32_t> objs;
    k.collectReads(value, objs);
    for (uint32_t& o : objs) o = k.rep(o);
    std::sort(objs.begin(), objs.end());
    objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
    k.watchers.resize(k.objects.size());
    for (uint32_t o : objs) k.watch(o, Watch{Watch::Assign, id});
  }
  // The input as a whole variable or net of one bit: for its edges.
  uint32_t object(uint32_t e, uint32_t scope, uint32_t node) {
    if (const Expr& x = k.exprs[e]; x.op == EOp::Read && k.objects[k.rep(x.a)].dims.empty()) return k.rep(x.a);
    std::vector<uint32_t> objs;
    k.collectReads(e, objs);
    const uint32_t net = w.object(k.rep(objs[0]), 1);
    k.objects[net].kind = ObjKind::Net, k.objects[net].net = elab::NetType::Wire;
    LVal l;
    l.obj = net, l.width = 1, l.node = node;
    k.lvals.push_back(l);
    Driver dr;
    dr.obj = net, dr.width = 1, dr.value = LogicVec::filled(1, Bit::Z), dr.scope = scope;
    k.objDrivers.resize(k.objects.size());
    k.objDrivers[net].push_back(static_cast<uint32_t>(k.drivers.size()));
    k.drivers.push_back(std::move(dr));
    assign(static_cast<uint32_t>(k.lvals.size() - 1), e, static_cast<uint32_t>(k.drivers.size() - 1), scope, node);
    return net;
  }
  // `always @(items) body`, one of the plan's own.
  void process(std::vector<std::pair<uint32_t, uint8_t>> items, Code body, uint32_t scope, uint32_t node) {
    EventControl ec;
    for (auto& [o, edge] : items) ec.items.push_back(EventItem{w.read(o, 0, node), edge}), ec.deps.push_back({o});
    Instr wait, back;
    wait.op = SOp::WaitEvent, wait.a = static_cast<uint32_t>(k.eventControls.size()), wait.scope = scope,
    wait.node = node;
    back.op = SOp::Jump, back.scope = scope, back.node = node;
    Code c;
    c.ins.push_back(wait);
    c.ins.insert(c.ins.end(), body.ins.begin(), body.ins.end());
    c.ins.push_back(back);
    k.eventControls.push_back(std::move(ec));
    k.codes.push_back(std::move(c));
    k.processes.emplace_back(static_cast<uint32_t>(k.codes.size() - 1), scope);
    k.processIsAlways.resize(k.processes.size(), 0);
    k.processIsAlways.back() = 1;
  }
  // The diagram as statements that give `to` its value; `vars`: an expression for each variable. They stand at 1 and
  // after.
  Code tests(const Diagram& d, const std::vector<uint32_t>& vars, uint32_t to, bool nba, uint32_t scope,
             uint32_t node) {
    Code c;
    std::map<uint32_t, uint32_t> at;                   // node or result -> its statement
    std::vector<std::pair<uint32_t, uint32_t>> jumps;  // statement -> where it goes
    std::vector<uint32_t> results;
    constexpr uint32_t kEnd = Diagram::kNode - 1;
    auto put = [&](SOp op, uint32_t b, uint32_t target) {
      Instr in;
      in.op = op, in.b = b, in.scope = scope, in.node = node;
      c.ins.push_back(in);
      jumps.emplace_back(static_cast<uint32_t>(c.ins.size() - 1), target);
      if (target < kEnd && std::ranges::find(results, target) == results.end()) results.push_back(target);
    };
    for (size_t i = d.nodes.size(); i-- > 0;) {  // from the top: all jumps go forward
      const Diagram::Node& n = d.nodes[i];
      at[static_cast<uint32_t>(Diagram::kNode + i)] = static_cast<uint32_t>(c.ins.size());
      const uint32_t var = vars[n.var];
      // `if (v === a) ... else if (v === b) ... else ...`, with as few tests as the three ways need. JumpIfNot goes on
      // where it holds.
      auto test = [&](Bit value, uint32_t yes) {
        put(SOp::JumpIfNot, expr(EOp::CaseNe, var, bit(value), 0, node), yes);
      };
      if (n.to[0] == n.to[2])
        test(Bit::One, n.to[1]), put(SOp::Jump, 0, n.to[0]);
      else if (n.to[1] == n.to[2])
        test(Bit::Zero, n.to[0]), put(SOp::Jump, 0, n.to[1]);
      else {
        test(Bit::One, n.to[1]);
        if (n.to[0] != n.to[1])
          test(Bit::Zero, n.to[0]);
        else
          test(Bit::Zero, n.to[1]);
        put(SOp::Jump, 0, n.to[2]);
      }
    }
    if (d.nodes.empty()) put(SOp::Jump, 0, d.top);
    std::vector<uint32_t> ends;
    for (uint32_t r : results) {
      at[r] = static_cast<uint32_t>(c.ins.size());
      if (r != Diagram::kKeep) {
        c.ins.push_back(w.assign(to, r < 3 ? bit(kBits[r]) : plain(vars[r - Diagram::kValue], node), scope, node));
        if (nba) c.ins.back().op = SOp::AssignNB, c.ins.back().c = kNone32;
      }
      ends.push_back(static_cast<uint32_t>(c.ins.size()));
      put(SOp::Jump, 0, kEnd);
    }
    at[kEnd] = static_cast<uint32_t>(c.ins.size());
    for (auto& [pc, target] : jumps) c.ins[pc].a = 1 + at.at(target);
    return c;
  }

  static void join(Code& to, Code more) {
    const uint32_t by = static_cast<uint32_t>(to.ins.size());
    for (Instr& in : more.ins) {
      if (in.op == SOp::Jump || in.op == SOp::JumpIfNot) in.a += by;
      to.ins.push_back(in);
    }
  }
  // A table with entries that never come up (kAny): without the variables that do not matter then. Whether the last
  // one, the state, is left.
  static constexpr uint32_t kAny = 9;
  static bool shorten(std::vector<uint32_t>& table, std::vector<uint32_t>& vars) {
    bool state = true;
    size_t below = table.size();
    for (size_t i = 0; i < vars.size();) {
      below /= 3;  // the entries between two values of variable i
      std::vector<uint32_t> less;
      bool same = true;
      for (size_t x = 0; x < table.size() && same; ++x) {
        if (x / below % 3) continue;
        uint32_t all = kAny;
        for (size_t b = 0; b < 3; ++b)
          if (const uint32_t v = table[x + b * below]; v != kAny) same = same && (all == kAny || all == v), all = v;
        less.push_back(all);
      }
      if (!same) {
        ++i;
        continue;
      }
      state = state && i + 1 < vars.size();
      table = std::move(less), vars.erase(vars.begin() + static_cast<ptrdiff_t>(i));
    }
    for (size_t step = 1; step < table.size(); step *= 3)  // what never comes up is as its neighbour is
      for (size_t x = 0; x < table.size(); ++x)
        if (x / step % 3 == 0)
          for (int round = 0; round < 2; ++round)
            for (size_t b = 0; b < 3; ++b)
              if (table[x + b * step] == kAny) table[x + b * step] = table[x + (b + 1) % 3 * step];
    std::ranges::replace(table, kAny, 2u);
    return state;
  }

  // ---- one primitive ----
  // Nested `?:` that has the values of the table, or kNone32: over some order of the inputs.
  uint32_t choice(const sim::UdpTable& t, const std::vector<uint32_t>& in, uint32_t node) {
    const uint32_t n = t.inputs();
    if (n > 5) return kNone32;
    std::vector<uint32_t> order(n);
    std::iota(order.begin(), order.end(), 0u);
    std::vector<Bit> v(n);
    do {
      // The known function, taken apart in this order: value(i, v) as `?:` has it, against the table.
      auto known = [&](uint32_t i, std::vector<Bit> x, auto&& self) -> Bit {  // x: the values so far, by input
        if (i == n) return t.evalComb(x);
        const uint32_t at = order[i];
        const Bit b = v[at];
        if (b == Bit::Zero || b == Bit::One) return x[at] = b, self(i + 1, x, self);
        x[at] = Bit::Zero;
        const Bit p = self(i + 1, x, self);
        x[at] = Bit::One;
        const Bit q = self(i + 1, x, self);
        return p == q ? p : Bit::X;
      };
      bool same = true;
      uint32_t all = 1;
      for (uint32_t i = 0; i < n; ++i) all *= 3;
      for (uint32_t c = 0; c < all && same; ++c) {
        uint32_t rest = c;
        for (uint32_t i = 0; i < n; ++i, rest /= 3) v[i] = kBits[rest % 3];
        same = known(0, v, known) == t.evalComb(v);
      }
      if (!same) continue;
      auto build = [&](uint32_t i, std::vector<Bit>& x,
                       auto&& self) -> uint32_t {  // an expression, or (below 3) a constant
        if (i == n) return digit(t.evalComb(x));
        const uint32_t at = order[i];
        x[at] = Bit::One;
        const uint32_t one = self(i + 1, x, self);
        x[at] = Bit::Zero;
        const uint32_t zero = self(i + 1, x, self);
        if (one == zero) return one;
        if (one == 1 && zero == 0) return kValues + plain(in[at], node);
        if (one == 0 && zero == 1) return kValues + expr(EOp::BitNot, in[at], 0, 0, node);
        auto text = [&](uint32_t r) {
          return r < 3 ? bit(kBits[r]) : r - kValues;
        };
        return kValues + expr(EOp::Cond, in[at], text(one), text(zero), node);
      };
      const uint32_t r = build(0, v, build);
      return r < 3 ? bit(kBits[r]) : r - kValues;
    } while (std::next_permutation(order.begin(), order.end()));
    return kNone32;
  }
  static constexpr uint32_t kValues = 3;

  bool combinational(const Gate& g) {
    const sim::UdpTable& t = k.udps[g.udp].table;
    const uint32_t n = t.inputs();
    uint32_t value = choice(t, g.inputs, g.node);
    if (value == kNone32) {
      uint32_t all = 1;
      for (uint32_t i = 0; i < n; ++i)
        if ((all *= 3) > kMostValues) return false;
      std::vector<uint32_t> table(all), objs;
      std::vector<Bit> v(n);
      for (uint32_t c = 0; c < all; ++c) {
        uint32_t rest = c;
        for (uint32_t i = n; i-- > 0; rest /= 3) v[i] = kBits[rest % 3];
        table[c] = digit(t.evalComb(v));
      }
      for (uint32_t e : g.inputs) k.collectReads(e, objs);
      for (uint32_t& o : objs) o = k.rep(o);
      std::sort(objs.begin(), objs.end());
      objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
      if (objs.empty()) return false;
      const uint32_t made = w.object(k.rep(k.drivers[g.outDrivers[0]].obj), 1);
      std::vector<std::pair<uint32_t, uint8_t>> items;
      for (uint32_t o : objs) items.emplace_back(o, 4);
      process(items, tests(Diagram(n, std::move(table), false), g.inputs, made, false, g.scope, g.node), g.scope,
              g.node);
      value = w.read(made, 0, g.node);
    }
    assign(g.outputs[0], value, g.outDrivers[0], g.scope, g.node);
    return true;
  }

  bool sequential(const Gate& g) {
    const elab::Udp& u = k.udps[g.udp];
    if (u.hasInitial && u.initial != Bit::X) return false;
    const uint32_t n = u.table.inputs();
    uint32_t sure = 0;
    for (uint32_t i = 0; i < n && i < 32; ++i)
      if (isKnown(g.inputs[i])) sure |= 1u << i;
    const Clocked& c = look(g.udp, sure);
    if (!c.good || (!c.levels && !clockedFit())) return false;
    std::vector<uint32_t> listed;  // the inputs whose edges count ...
    for (uint32_t i = 0; i < n; ++i) {
      if (!c.edges[i] || c.levels) continue;
      if (moving(g.inputs[i])) {
        listed.push_back(i);
        continue;
      }
      // One that has its value from time 0 on: the change from x comes first of all, when the state is x, and leaves it
      // so.
      std::vector<Bit> x(n, Bit::X);
      for (Bit b : kBits) {
        x[i] = b;
        if (b != Bit::X && next(u.table, x, Bit::X, static_cast<int>(i), Bit::X) != Bit::X) return false;
      }
    }
    if (!c.levels && listed.empty()) return false;
    uint32_t all = 3;
    for (uint32_t i = 0; i < n + listed.size(); ++i)
      if ((all *= 3) > kMostValues) return false;
    const uint32_t q = w.object(k.rep(k.drivers[g.outDrivers[0]].obj), 1);
    // The variables: of the listed inputs what they were and are, the other inputs, the state.
    std::vector<uint32_t> vars;
    std::vector<std::pair<uint32_t, uint8_t>> items;
    std::vector<uint32_t> isAt(n), wasAt(n, kNone32);
    for (uint32_t i : listed) {
      const uint32_t o = object(g.inputs[i], g.scope, g.node);
      auto [it, isNew] = before.try_emplace(o, 0);
      if (isNew) {
        it->second = w.object(q, 1);
        Code c1;
        c1.ins.push_back(w.assign(it->second, w.read(o, 0, g.node), g.scope, g.node));
        c1.ins.back().op = SOp::AssignNB, c1.ins.back().c = kNone32;
        process({{o, 1}, {o, 2}}, std::move(c1), g.scope, g.node);
      }
      wasAt[i] = static_cast<uint32_t>(vars.size()), vars.push_back(w.read(before[o], 0, g.node));
      isAt[i] = static_cast<uint32_t>(vars.size()), vars.push_back(w.read(o, 0, g.node));
      for (uint8_t edge : {1, 2})
        if ((c.edges[i] & edge) && std::ranges::find(items, std::pair<uint32_t, uint8_t>{o, edge}) == items.end())
          items.emplace_back(o, edge);
    }
    for (uint32_t i = 0; i < n; ++i)
      if (wasAt[i] == kNone32) isAt[i] = static_cast<uint32_t>(vars.size()), vars.push_back(g.inputs[i]);
    const uint32_t count = static_cast<uint32_t>(vars.size()) + 1;
    vars.push_back(w.read(q, 0, g.node));
    std::vector<uint32_t> table(all);
    std::vector<Bit> v(count), in(n);
    for (uint32_t x = 0; x < all; ++x) {
      uint32_t rest = x;
      for (uint32_t i = count; i-- > 0; rest /= 3) v[i] = kBits[rest % 3];
      for (uint32_t i = 0; i < n; ++i) in[i] = v[wasAt[i] == kNone32 ? isAt[i] : wasAt[i]];
      Bit state = v.back();
      if (c.levels) {
        const Bit first = in[0];
        state = next(u.table, in, state, 0, first == Bit::One ? Bit::Zero : Bit::One);
      }
      for (uint32_t i : listed) {  // the changes in terminal order (Kernel::udpInputs)
        const Bit was = in[i];
        in[i] = v[isAt[i]];
        if (was != in[i]) state = next(u.table, in, state, static_cast<int>(i), was);
      }
      table[x] = digit(state);
    }
    if (c.levels) {
      std::vector<uint32_t> objs;
      for (uint32_t e : g.inputs) k.collectReads(e, objs);
      for (uint32_t& o : objs) o = k.rep(o);
      std::sort(objs.begin(), objs.end());
      objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
      if (objs.empty()) return false;
      for (uint32_t o : objs) items.emplace_back(o, 4);
    }
    Code body;
    if (!c.levels && std::ranges::all_of(listed, [&](uint32_t i) {
          return sure >> i & 1;
        })) {  // x -> 0 or 1 comes once: a shorter body for ever after
      std::vector<uint32_t> usual = table, mine = vars;
      for (uint32_t x = 0; x < all; ++x) {
        uint32_t rest = x;
        for (uint32_t i = count; i-- > 0; rest /= 3) v[i] = kBits[rest % 3];
        bool known1 = true, edge = false;
        for (uint32_t i : listed) {
          known1 = known1 && v[wasAt[i]] != Bit::X && v[isAt[i]] != Bit::X;
          edge = edge || (v[wasAt[i]] != v[isAt[i]] && (c.edges[i] & (v[isAt[i]] == Bit::One ? 1 : 2)));
        }
        if (!known1 || !edge) usual[x] = kAny;
      }
      for (uint32_t i : listed)
        body.ins.push_back(
            Instr{SOp::JumpIfNot, 0, 0, expr(EOp::CaseNe, vars[wasAt[i]], bit(Bit::X), 0, g.node), 0, g.node, g.scope});
      const bool state = shorten(usual, mine);
      join(body,
           tests(Diagram(static_cast<uint32_t>(mine.size()), std::move(usual), state), mine, q, true, g.scope, g.node));
      body.ins.push_back(Instr{SOp::Jump, 0, 0, 0, 0, g.node, g.scope});
      const uint32_t rest = static_cast<uint32_t>(body.ins.size());
      join(body, tests(Diagram(count, std::move(table), true), vars, q, true, g.scope, g.node));
      for (size_t i = 0; i < listed.size(); ++i) body.ins[i].a = 1 + rest;
      body.ins[rest - 1].a = 1 + static_cast<uint32_t>(body.ins.size());
    } else {
      body = tests(Diagram(count, std::move(table), true), vars, q, !c.levels, g.scope, g.node);
    }
    process(items, std::move(body), g.scope, g.node);
    assign(g.outputs[0], w.read(q, 0, g.node), g.outDrivers[0], g.scope, g.node);
    return true;
  }
};

}  // namespace

std::vector<uint8_t> lowerUdps(Kernel& k, Rewriter& w) {
  std::vector<uint8_t> gone(k.gates.size(), 0);
  Lowering l{k, w};
  for (uint32_t i = 0; i < gone.size(); ++i) {
    const Gate g = k.gates[i];
    if (g.kind != GateKind::Udp || g.delays || g.str0 != 6 || g.str1 != 6 || g.outputs.size() != 1 ||
        g.outDrivers.size() != 1 || !k.udps[g.udp].valid || g.inputs.size() != k.udps[g.udp].table.inputs())
      continue;
    if (std::ranges::any_of(g.inputs,
                            [&](uint32_t e) { return k.exprs[e].width != 1 || k.exprs[e].isReal() || w.hasCall(e); }) ||
        k.drivers[g.outDrivers[0]].obj == kNone32)
      continue;
    if (l.moves.empty()) l.findMoves();
    gone[i] = k.udps[g.udp].table.sequential() ? l.sequential(g) : l.combinational(g);
  }
  return gone;
}

}  // namespace vams::dig
