// Primitives: the gates and switches of IEEE 1364-2005 clause 7 and user-defined primitives (clause 8),
// as logic, tristate drivers, latches and flip-flops (gen.h).
#include <algorithm>
#include <utility>

#include "gen.h"

namespace vams::rtlil {

// The terminals of a primitive's instances, one entry per gate of an array: first the wires of the
// outputs, then the values of the inputs, one bit each.
std::vector<std::vector<Sig>> ModuleGen::terminals(uint32_t scope, uint32_t body, bool lastIsInput) {
  std::vector<uint32_t> terms;
  uint32_t count = 1;
  for (uint32_t t : sim.ast.list(NodeId(body))) {
    Dim r;
    if (sim.kind(t) != NodeKind::Range)
      terms.push_back(t);
    else if (sim.evalRange(scope, t, r))
      count = r.size();
  }
  const size_t outputs = lastIsInput ? terms.size() - 1 : 1;
  std::vector<std::vector<Sig>> out(count);
  const bool saved = std::exchange(sim.implicitNetsAllowed, true);
  for (size_t t = 0; t < terms.size(); ++t) {
    const Sig s = t < outputs ? targetSig(sim.bindLval(scope, terms[t], true, false), terms[t])
                              : ev(sim.finish(sim.bindSelf(scope, terms[t], false)));
    for (uint32_t k = 0; k < count; ++k)
      out[k].push_back(net.slice(s, count > 1 && s.width == count ? count - 1 - k : 0, 1));
  }
  sim.implicitNetsAllowed = saved;
  return out;
}

// ---- gates and switches (clause 7) ------------------------------------------------------------
// The value a gate drives; width 0: a primitive without a direction.
Sig ModuleGen::gateValue(TK kind, std::span<const Sig> in) {
  const Sig z = net.filled(1, 'z');
  switch (kind) {
    case TK::KwAnd: return net.reduce(Op::ReduceAnd, net.concat(in));
    case TK::KwNand: return net.bitNot(net.reduce(Op::ReduceAnd, net.concat(in)));
    case TK::KwOr: return net.reduce(Op::ReduceOr, net.concat(in));
    case TK::KwNor: return net.bitNot(net.reduce(Op::ReduceOr, net.concat(in)));
    case TK::KwXor: return net.reduce(Op::ReduceXor, net.concat(in));
    case TK::KwXnor: return net.bitNot(net.reduce(Op::ReduceXor, net.concat(in)));
    case TK::KwBuf: return in[0];
    case TK::KwNot: return net.bitNot(in[0]);
    case TK::KwBufif0:
    case TK::KwPmos:
    case TK::KwRpmos: return net.mux(in[1], in[0], z);
    case TK::KwBufif1:
    case TK::KwNmos:
    case TK::KwRnmos: return net.mux(in[1], z, in[0]);
    case TK::KwNotif0: return net.mux(in[1], net.bitNot(in[0]), z);
    case TK::KwNotif1: return net.mux(in[1], z, net.bitNot(in[0]));
    case TK::KwCmos:
    case TK::KwRcmos: return net.mux(net.orBit(in[1], net.bitNot(in[2])), z, in[0]);
    case TK::KwPullup: return net.bit(true);
    case TK::KwPulldown: return net.bit(false);
    default: return {};
  }
}

void ModuleGen::gate(uint32_t scope, uint32_t node) {
  const TK kind = sim.tokKind(sim.ast.mainToken(NodeId(node)));
  const std::string word(sim.tokText(sim.ast.mainToken(NodeId(node))));
  switch (kind) {
    case TK::KwTran:
    case TK::KwRtran:
    case TK::KwTranif0:
    case TK::KwTranif1:
    case TK::KwRtranif0:
    case TK::KwRtranif1: return refuse(node, "the bidirectional switch `" + word + "`");
    case TK::KwRnmos:
    case TK::KwRpmos:
    case TK::KwRcmos: ignored(node, "the lower strength behind the resistive switch `" + word + "`"); break;
    default: break;
  }
  Driver d;
  if (kind == TK::KwPullup || kind == TK::KwPulldown) d.s0 = d.s1 = kPull;
  const std::vector<uint32_t> children(sim.ast.list(NodeId(node)).begin(), sim.ast.list(NodeId(node)).end());
  for (uint32_t c : children) {
    if (sim.kind(c) == NodeKind::Delay) {
      ignored(c, "the delay of a gate");
    } else if (sim.kind(c) == NodeKind::Strength) {
      sim.strengthOf(c, d.s0, d.s1);
      if (kind == TK::KwPullup) d.s0 = d.s1;  // only the strength of its own level counts (7.8)
      if (kind == TK::KwPulldown) d.s1 = d.s0;
    } else if (sim.kind(c) == NodeKind::InstanceBody) {
      net.node = d.node = c;
      const bool manyOutputs = kind == TK::KwBuf || kind == TK::KwNot;
      for (const std::vector<Sig>& t : terminals(scope, c, manyOutputs)) {
        const size_t outputs = manyOutputs ? t.size() - 1 : 1;
        const Sig v = gateValue(kind, std::span(t).subspan(outputs));
        for (size_t o = 0; o < outputs; ++o) driveSignal(t[o], v, d);
      }
    }
  }
}

// ---- user-defined primitives (clause 8) -------------------------------------------------------
// The table is asked for every input change between known values, and the answers say what kind of
// element it is. What the table leaves x is any value.
namespace {
constexpr uint32_t kMaxInputs = 12;

// The answer to one situation for state 0 and state 1: '0', '1', or 'x' (any value).
struct Next {
  char at[2] = {'x', 'x'};
  bool agree(const Next& o) const {
    for (int q = 0; q < 2; ++q)
      if (at[q] != 'x' && o.at[q] != 'x' && at[q] != o.at[q]) return false;
    return true;
  }
  void join(const Next& o) {
    for (int q = 0; q < 2; ++q)
      if (at[q] == 'x') at[q] = o.at[q];
  }
  bool holds() const { return at[0] != '1' && at[1] != '0'; }
  bool sets() const { return !holds() && at[0] != '0' && at[1] != '0'; }
  bool clears() const { return !holds() && at[0] != '1' && at[1] != '1'; }
};
char charOf(Bit b) {
  return b == Bit::Zero ? '0' : b == Bit::One ? '1' : 'x';
}

// A user-defined primitive as an element: v is a combination of its inputs, bit c of it input c.
struct Element {
  explicit Element(const elab::Udp& udp) : u(udp), n(udp.inputs), rows(1u << udp.inputs), level(rows), edge(rows) {}
  const elab::Udp& u;
  uint32_t n, rows;
  std::vector<Next> level;   // while the inputs stay at v
  uint32_t clock = kNone32;  // a flip-flop: the input whose edge loads it ...
  bool negative = false;
  std::vector<Next> edge;  // ... and what it loads when the inputs are v after the edge

  std::string combinational() const {
    std::string table;
    for (uint32_t v = 0; v < rows; ++v) table += charOf(u.table.evalComb(inputs(v)));
    return table;
  }
  // Latch or flip-flop: nullptr, or why it is neither.
  const char* classify() {
    changes_.resize(size_t(rows) * n);
    for (uint32_t v = 0; v < rows; ++v)
      for (uint32_t c = 0; c < n; ++c)
        for (int q = 0; q < 2; ++q)
          changes_[size_t(v) * n + c].at[q] = charOf(u.table.evalSeq(
              inputs(v), q ? Bit::One : Bit::Zero, static_cast<int>(c), (v >> c) & 1 ? Bit::Zero : Bit::One));
    if (!onlyLevels(kNone32)) {
      while (++clock < n && !isClock(clock)) {
      }
      if (clock == n) return "it is neither a latch nor a register of one clock edge";
    }
    for (uint32_t v = 0; v < rows; ++v) {
      const Next& l = level[v];
      if (!l.holds() && !l.sets() && !l.clears()) return "it inverts its state as long as its inputs stay";
      if (clock == kNone32 || !afterEdge(v) || l.holds()) continue;
      for (char next : edge[v].at)
        if (next != 'x' && next != (l.sets() ? '1' : '0')) return "a clock edge acts against its set or reset";
    }
    return nullptr;
  }
  bool afterEdge(uint32_t v) const { return ((v >> clock) & 1) != negative; }

 private:
  std::vector<Bit> inputs(uint32_t v) const {
    std::vector<Bit> in(n);
    for (uint32_t i = 0; i < n; ++i) in[i] = (v >> i) & 1 ? Bit::One : Bit::Zero;
    return in;
  }
  const Next& change(uint32_t v, uint32_t c) const { return changes_[size_t(v) * n + c]; }
  // Whether it makes no difference which input changed last, `skip` left out; fills `level`.
  bool onlyLevels(uint32_t skip) {
    for (uint32_t v = 0; v < rows; ++v) {
      level[v] = Next{};
      for (uint32_t c = 0; c < n; ++c) {
        if (c == skip) continue;
        if (!level[v].agree(change(v, c))) return false;
        level[v].join(change(v, c));
      }
    }
    return true;
  }
  // Whether input c alone has edges: one of its two does something of its own.
  bool isClock(uint32_t c) {
    if (!onlyLevels(c)) return false;
    bool plain[2] = {true, true};  // the edge to this value does what the level does
    bool apart = true;             // the levels do not depend on this input's
    for (uint32_t v = 0; v < rows; ++v) {
      plain[(v >> c) & 1] = plain[(v >> c) & 1] && level[v].agree(change(v, c));
      apart = apart && level[v].agree(level[v ^ (1u << c)]);
    }
    if (!apart || plain[0] == plain[1]) return false;
    negative = !plain[0];
    for (uint32_t v = 0; v < rows; ++v) level[v].join(level[v ^ (1u << c)]);
    for (uint32_t v = 0; v < rows; ++v) edge[v] = change(v, c);
    return true;
  }
  std::vector<Next> changes_;  // [v * n + c]: input c has just changed and the inputs are now v
};
}  // namespace

void ModuleGen::udpInstance(uint32_t scope, uint32_t node, uint32_t body, uint32_t index) {
  const elab::Udp& u = sim.udps[index];
  const std::string what = "the primitive `" + std::string(sim.symText(u.name)) + "`";
  if (uint32_t l = sim.ast.lhs(NodeId(node)); l != 0) ignored(l, "the delay or strength of a primitive");
  if (u.inputs > kMaxInputs) return refuse(body, what, "it has more than " + std::to_string(kMaxInputs) + " inputs");
  Element e(u);
  if (const char* why = u.sequential ? e.classify() : nullptr) return refuse(body, what, why);
  auto table = [&](auto&& bitOf) {
    std::string t;
    for (uint32_t v = 0; v < e.rows; ++v) t += bitOf(v);
    return t;
  };
  const std::string sets = table([&](uint32_t v) { return e.level[v].sets() ? '1' : '0'; });
  const std::string clears = table([&](uint32_t v) { return e.level[v].clears() ? '1' : '0'; });
  const std::string on = table([&](uint32_t v) { return e.level[v].holds() ? '0' : '1'; });
  const std::string held = table([&](uint32_t v) { return e.level[v].holds() ? 'x' : sets[v]; });
  std::string data;  // by the state and the inputs; after the edge the clock is at its new value
  for (int q = 0; q < 2 && e.clock != kNone32; ++q)
    data += table([&](uint32_t v) { return e.afterEdge(v) ? e.edge[v].at[q] : 'x'; });

  for (const std::vector<Sig>& t : terminals(scope, body, false)) {
    const Sig all = net.concat(std::span(t).subspan(1));
    net.node = body;
    Driver d;
    d.node = body;
    if (!u.sequential) {
      driveSignal(t[0], net.lut(all, e.combinational()), d);
      continue;
    }
    Cell c;
    c.node = body;
    c.y = t[0];
    if (e.clock == kNone32) {
      d.kind = Driver::Latch;
      c.op = Op::Dlatch;
      c.in[0] = net.lut(all, on), c.in[1] = net.lut(all, held);
    } else {
      const Sig set = net.lut(all, sets), clear = net.lut(all, clears);
      const bool anySet = !net.isConst(set), anyClear = !net.isConst(clear);
      d.kind = Driver::Register;
      c.op = anySet && anyClear ? Op::Dffsr : anySet || anyClear ? Op::Adff : Op::Dff;
      if (e.negative) c.flags = F_ClkLow;
      c.in[0] = t[1 + e.clock];
      c.in[1] = net.lut(net.concat({all, t[0]}), data);
      if (c.op == Op::Dffsr) c.in[3] = set, c.in[4] = clear;
      if (c.op == Op::Adff) c.in[3] = anySet ? set : clear, c.in[4] = net.bit(anySet);
    }
    const Chunk to = net.of(t[0])[0];
    const uint32_t obj = net.wires[to.wire].obj;
    if (obj == kNone32) continue;  // outside its vector: nobody reads it
    d.cell = net.addCell(c);
    driveSignal(t[0], t[0], d);
    if (!u.hasInitial) continue;
    auto [it, fresh] = initVal.emplace(obj, LogicVec());
    if (fresh) it->second = LogicVec::filled(totalWidth(obj), Bit::X);
    it->second.setBit(net.wires[to.wire].elem * decl(obj).width + to.lo, u.initial);
  }
}

}  // namespace vams::rtlil
