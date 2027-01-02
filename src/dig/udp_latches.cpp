// Latches between flip-flops that are primitives and what `<=` writes (udp_plan.cpp, someoneTells).
//
// A primitive without a delay gives its output at the edge, and a latch that is open then lets it pass. When a `<=` of the same time step
// closes the latch, it holds the new output. As a process that writes with `<=` itself the flip-flop would come together with what closes the
// latch, and the latch would hold the old one. Nor may what a `<=` writes pass a latch that the flip-flop has closed before. No order of
// evaluation mends that, and the kernels write all registers at once. So where there is such a latch the flip-flops stay primitives.
//
//   * what holds a value: an `always` block that leaves a variable unwritten on some path, a primitive whose table goes by levels and keeps its
//     state, and logic in a loop (two nand gates, `assign q = en ? d : q`);
//   * it closes by what its conditions read, by an input that decides whether the table keeps its state, by any input of the loop;
//   * a flip-flop comes as far as zero-delay logic leads, through other latches, too;
//   * what closes moves with a `<=` if that logic leads back to a variable that one writes. Not one from which everything comes that makes the
//     flip-flop move: then the latch has closed before (a clock gate on a divided clock, with an enable from that clock).
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <set>

#include "vams/dig/kernel.h"
#include "vams/dig/rewrite.h"

namespace vams::dig {
namespace {

using Objs = std::vector<uint32_t>;
constexpr std::array<Bit, 3> kBits{Bit::Zero, Bit::One, Bit::X};

struct Latches {
  const Kernel& k;
  const Rewriter& w;
  const std::function<bool(const Gate&)>& clocked;  // a flip-flop that would become a process
  const std::function<bool(const ContAssign&)>& delayed;
  const std::function<bool(const Gate&)>& slow;
  const size_t n = k.objects.size();
  std::vector<Objs> from{};      // per object: what it follows at once
  std::vector<uint8_t> late{};   // ... a `<=` writes it
  std::vector<uint32_t> cell{};  // ... the flip-flop whose output it is, + 1
  struct Holder {
    Objs data, close;
  };
  std::vector<Holder> holders{};

  Objs reads(uint32_t expr) const {
    Objs o;
    k.collectReads(expr, o);
    for (uint32_t& x : o) x = k.rep(x);
    return o;
  }
  static void add(Objs& to, const Objs& more) { to.insert(to.end(), more.begin(), more.end()); }

  // The items of a `case` without a default name every value of the selector.
  bool namesAll(const Instr& in) const {
    const uint32_t width = k.exprs[in.a].width;
    if (in.flags || width > 12) return false;
    std::set<uint64_t> named;
    for (uint32_t i = 0; i < k.extra[in.b]; i += 2)
      if (const Expr& e = k.exprs[k.extra[in.b + 1 + i]]; e.op == EOp::Const && e.width <= 64 && !k.consts[e.a].b()[0])
        named.insert(k.consts[e.a].a()[0]);
    return named.size() >= uint64_t(1) << width && *named.rbegin() < uint64_t(1) << width;
  }
  // Whether a path through the block `always @(...) body` leaves one of `writes` as it was. (A way back, of a loop, adds nothing.)
  bool holds(const Code& c, const Objs& writes) const {
    const size_t last = c.ins.size() - 1;
    std::vector<std::set<uint32_t>> done(c.ins.size());  // written on every path to a statement
    std::vector<uint8_t> met(c.ins.size(), 0);
    met[1] = 1;
    for (size_t pc = 1; pc < last; ++pc) {
      if (!met[pc]) continue;
      const Instr& in = c.ins[pc];
      std::set<uint32_t> now = done[pc];
      if (in.op == SOp::Assign)
        w.eachTarget(in.a, [&](uint32_t l) {
          if (k.lvals[l].op == LOp::Whole && k.lvals[l].index == kNone32) now.insert(k.rep(k.lvals[l].obj));
        });
      auto to = [&](size_t at) {
        if (at <= pc || at > last) return;
        if (!std::exchange(met[at], 1))
          done[at] = now;
        else
          std::erase_if(done[at], [&](uint32_t o) { return !now.contains(o); });
      };
      switch (in.op) {
        case SOp::Jump: to(in.a); break;
        case SOp::JumpIfNot: to(pc + 1), to(in.a); break;
        case SOp::Case:
          for (uint32_t i = 0; i < k.extra[in.b]; i += 2) to(k.extra[in.b + 2 + i]);
          if (!namesAll(in)) to(in.c);
          break;
        default: to(pc + 1);
      }
    }
    return met[last] && std::ranges::any_of(writes, [&](uint32_t o) { return !done[last].contains(o); });
  }

  void processes() {
    for (const auto& [id, scope] : k.processes) {
      const Code& c = k.codes[id];
      Objs in, out, close;
      for (const Instr& i : c.ins) {
        if (i.op == SOp::AssignNB) {
          Objs o;
          w.lvalObjs(i.a, o);
          for (uint32_t x : o) late[k.rep(x)] = 1;
        }
        if (i.op == SOp::JumpIfNot) add(close, reads(i.b));
        if (i.op == SOp::Case) {
          add(close, reads(i.a));
          for (uint32_t n1 = 0; n1 < k.extra[i.b]; n1 += 2) add(close, reads(k.extra[i.b + 1 + n1]));
        }
      }
      if (c.ins.size() < 3 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump) continue;
      const EventControl& ec = k.eventControls[c.ins[0].a];
      if (std::ranges::any_of(ec.items, [](const EventItem& i) { return i.edge & 3; })) continue;  // (clocked)
      std::set<uint32_t> named;  // what it reads beside that does not run it, and passes nothing on
      for (const std::vector<uint32_t>& d : ec.deps)
        for (uint32_t o : d) named.insert(k.rep(o));
      w.eachExpr(c, [&](uint32_t e) { add(in, reads(e)); }, [](uint32_t) {});
      std::erase_if(in, [&](uint32_t o) { return !named.contains(o); });
      for (const Instr& i : c.ins)
        if (i.op == SOp::Assign)
          w.eachTarget(i.a, [&](uint32_t l) {
            if (k.lvals[l].obj != kNone32) out.push_back(k.rep(k.lvals[l].obj));
          });
      const Objs also = in;
      std::erase_if(
          in, [&](uint32_t o) { return std::ranges::contains(out, o); });  // (a value on its way through the block)
      for (uint32_t o : out) add(from[o], in);
      if (!out.empty() && holds(c, out)) holders.push_back({also, close});
    }
  }

  // Input `i` decides whether the state stays, and with another value of it the output goes by input `j`.
  static bool closes(const sim::UdpTable& t, uint32_t i, uint32_t j) {
    const uint32_t n = t.inputs();
    uint32_t all = 1;
    for (uint32_t a = 0; a < n; ++a)
      if ((all *= 3) > 20000) return true;
    std::vector<Bit> in(n);
    auto next = [&](Bit state) {
      const uint32_t at = i ? 0 : 1 % n;  // (it goes by levels: whichever has changed)
      return t.evalSeq(in, state, static_cast<int>(at), in[at] == Bit::One ? Bit::Zero : Bit::One);
    };
    for (uint32_t x = 0; x < all; ++x) {
      for (uint32_t a = 0, rest = x; a < n; ++a, rest /= 3) in[a] = kBits[rest % 3];
      if (in[j] != Bit::Zero || next(Bit::Zero) != Bit::Zero || next(Bit::One) != Bit::One)
        continue;  // it stands, with this value of i
      for (Bit open : kBits) {
        in[i] = open;
        in[j] = Bit::Zero;
        const Bit low = next(Bit::X);
        in[j] = Bit::One;
        if (next(Bit::X) != low) return true;
        in[j] = Bit::Zero;
      }
    }
    return false;
  }

  // An edge of input `i` between 0 and 1 makes the flip-flop move, in some situation without an x.
  static bool movesBy(const sim::UdpTable& t, uint32_t i) {
    const uint32_t n = t.inputs();
    if (n > 12) return true;
    std::vector<Bit> in(n);
    for (uint32_t x = 0; x < 1u << n; ++x)
      for (Bit state : {Bit::Zero, Bit::One}) {
        for (uint32_t a = 0; a < n; ++a) in[a] = x >> a & 1 ? Bit::One : Bit::Zero;
        if (t.evalSeq(in, state, static_cast<int>(i), in[i] == Bit::One ? Bit::Zero : Bit::One) != state) return true;
      }
    return false;
  }

  void gates() {
    for (uint32_t id = 0; id < k.gates.size(); ++id) {
      const Gate& g = k.gates[id];
      if (slow(g)) continue;
      const bool state = g.kind == GateKind::Udp && k.udps[g.udp].table.sequential();
      for (uint32_t d : g.outDrivers) {
        if (k.drivers[d].obj == kNone32) continue;
        const uint32_t o = k.rep(k.drivers[d].obj);
        if (state && clocked(g)) {
          cell[o] = id + 1;
          continue;
        }
        for (uint32_t e : g.inputs) add(from[o], reads(e));
      }
      if (!state || clocked(g)) continue;
      const sim::UdpTable& t = k.udps[g.udp].table;
      for (uint32_t i = 0; i < g.inputs.size(); ++i)
        for (uint32_t j = 0; j < g.inputs.size(); ++j)
          if (i != j && closes(t, i, j)) holders.push_back({reads(g.inputs[j]), reads(g.inputs[i])});
    }
  }
  void assigns() {
    for (const ContAssign& a : k.assigns) {
      if (a.collapsed || delayed(a)) continue;
      const Objs in = reads(a.expr);
      for (uint32_t d : a.drivers)
        if (k.drivers[d].obj != kNone32) add(from[k.rep(k.drivers[d].obj)], in);
    }
  }
  // Each object that is in a loop of the logic, or between two: what it follows both passes it on and closes it.
  void loops() {
    std::vector<Objs> to(n);
    std::vector<uint32_t> before(n, 0), behind(n, 0);
    for (uint32_t o = 0; o < n; ++o) {
      std::ranges::sort(from[o]);
      from[o].erase(std::unique(from[o].begin(), from[o].end()), from[o].end());
      for (uint32_t x : from[o]) to[x].push_back(o);
    }
    for (uint32_t o = 0; o < n; ++o) before[o] = static_cast<uint32_t>(from[o].size());
    std::vector<uint8_t> out(n, 0);
    auto peel = [&](std::vector<uint32_t>& count,
                    const std::vector<Objs>& on) {  // those that nothing leads to, one after the other
      Objs todo;
      for (uint32_t o = 0; o < n; ++o)
        if (!out[o] && !count[o]) todo.push_back(o), out[o] = 1;
      while (!todo.empty()) {
        const uint32_t o = todo.back();
        todo.pop_back();
        for (uint32_t x : on[o])
          if (!out[x] && !--count[x]) out[x] = 1, todo.push_back(x);
      }
    };
    peel(before, to);
    for (uint32_t o = 0; o < n; ++o)
      behind[o] = static_cast<uint32_t>(std::ranges::count_if(to[o], [&](uint32_t x) { return !out[x]; }));
    peel(behind, from);
    for (uint32_t o = 0; o < n; ++o)
      if (!out[o]) holders.push_back({from[o], from[o]});
  }

  // What the logic leads back to from these: variables that `<=` writes, flip-flops.
  std::vector<uint32_t> seen = std::vector<uint32_t>(n, 0);
  uint32_t round = 0;
  void back(Objs todo, Objs* lates, Objs* cells) {
    ++round;
    for (uint32_t o : todo) seen[o] = round;
    while (!todo.empty()) {
      const uint32_t o = todo.back();
      todo.pop_back();
      if (late[o] && lates) lates->push_back(o);
      if (cell[o] && cells) cells->push_back(cell[o] - 1);
      for (uint32_t x : from[o])
        if (std::exchange(seen[x], round) != round) todo.push_back(x);
    }
  }
  bool any() {
    from.resize(n), late.assign(n, 0), cell.assign(n, 0);
    processes(), gates(), assigns(), loops();
    std::map<std::pair<uint32_t, uint32_t>, bool> moves;  // (table, input) -> ...
    // Whether one of the flip-flops moves without one of these variables.
    auto apart = [&](const Objs& lates, const Objs& cells) {
      for (uint32_t c : cells) {
        const Gate& g = k.gates[c];
        for (uint32_t i = 0; i < g.inputs.size() && !lates.empty(); ++i) {
          auto [it, isNew] = moves.try_emplace({g.udp, i}, false);
          if (isNew) it->second = movesBy(k.udps[g.udp].table, i);
          if (!it->second) continue;
          Objs roots;
          back(reads(g.inputs[i]), &roots, nullptr);
          if (std::ranges::any_of(lates, [&](uint32_t o) { return !std::ranges::contains(roots, o); })) return true;
        }
      }
      return false;
    };
    for (const Holder& h : holders) {
      Objs closeLates, closeCells, lates, cells, data = h.data;
      back(h.close, &closeLates, &closeCells);
      if (closeLates.empty() && closeCells.empty()) continue;
      add(data, h.close);
      back(std::move(data), &lates, &cells);
      if (apart(closeLates, cells) || apart(lates, closeCells)) return true;
    }
    return false;
  }
};

}  // namespace

bool latchesCloseLate(const Kernel& k, const Rewriter& w, const std::function<bool(const Gate&)>& clocked,
                      const std::function<bool(const ContAssign&)>& delayed,
                      const std::function<bool(const Gate&)>& slow) {
  if (std::ranges::none_of(k.gates, clocked)) return false;
  return Latches{k, w, clocked, delayed, slow}.any();
}

}  // namespace vams::dig
