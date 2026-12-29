// User-defined primitives (IEEE 1364-2005 clause 8) as logic, latches and flip-flops: the
// table is asked for every input change between known values, and the answers say what kind
// of element it is. What the table leaves x is any value.
#include "gen.h"

namespace vams::rtlil {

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
}  // namespace

void ModuleGen::udpInstance(uint32_t scope, uint32_t node, uint32_t body, uint32_t index) {
  const elab::Udp& u = sim.udps[index];
  const uint32_t n = u.inputs;
  const std::string name(sim.symText(u.name));
  if (uint32_t l = sim.ast.lhs(NodeId(node)); l != 0) ignored(l, "the delay or strength of a primitive");
  if (n > kMaxInputs)
    return refuse(body, "the primitive `" + name + "`", "it has more than " + std::to_string(kMaxInputs) + " inputs");
  std::vector<uint32_t> terms;
  uint32_t count = 1;
  for (uint32_t t : sim.ast.list(NodeId(body))) {
    Dim r;
    if (sim.kind(t) != NodeKind::Range)
      terms.push_back(t);
    else if (sim.evalRange(scope, t, r))
      count = r.size();
  }
  const uint32_t rows = 1u << n;
  std::vector<Bit> in(n);
  auto load = [&](uint32_t v) {
    for (uint32_t i = 0; i < n; ++i) in[i] = (v >> i) & 1 ? Bit::One : Bit::Zero;
  };
  std::string table(rows, 'x');
  std::vector<Next> level(rows), edge(rows);
  uint32_t clock = kNone32;
  bool negative = false;
  if (!u.sequential) {
    for (uint32_t v = 0; v < rows; ++v) load(v), table[v] = charOf(u.table.evalComb(in));
  } else {
    // next[v * n + c]: input c has just changed and the inputs are now v.
    std::vector<Next> next(size_t(rows) * n);
    for (uint32_t v = 0; v < rows; ++v) {
      load(v);
      for (uint32_t c = 0; c < n; ++c)
        for (int q = 0; q < 2; ++q)
          next[size_t(v) * n + c].at[q] = charOf(
              u.table.evalSeq(in, q ? Bit::One : Bit::Zero, static_cast<int>(c), (v >> c) & 1 ? Bit::Zero : Bit::One));
    }
    // The answers without input `skip` agree: then only the levels count.
    auto levels = [&](uint32_t skip) {
      for (uint32_t v = 0; v < rows; ++v) {
        level[v] = Next{};
        for (uint32_t c = 0; c < n; ++c) {
          if (c == skip) continue;
          if (!level[v].agree(next[size_t(v) * n + c])) return false;
          level[v].join(next[size_t(v) * n + c]);
        }
      }
      return true;
    };
    if (!levels(kNone32)) {
      for (uint32_t c = 0; c < n && clock == kNone32; ++c) {
        if (!levels(c)) continue;
        bool plain[2] = {true, true};  // the edge to this value does what the level does
        bool apart = true;             // the levels do not depend on the clock's
        for (uint32_t v = 0; v < rows; ++v) {
          const Next& e = next[size_t(v) * n + c];
          plain[(v >> c) & 1] = plain[(v >> c) & 1] && level[v].agree(e);
          apart = apart && level[v].agree(level[v ^ (1u << c)]);
        }
        if (!apart || plain[0] == plain[1]) continue;
        clock = c;
        negative = !plain[0];
        for (uint32_t v = 0; v < rows; ++v) level[v].join(level[v ^ (1u << c)]);
        for (uint32_t v = 0; v < rows; ++v) edge[v] = next[size_t(v) * n + c];
      }
      if (clock == kNone32)
        return refuse(body, "the primitive `" + name + "`", "it is neither a latch nor a register of one clock edge");
    }
    for (uint32_t v = 0; v < rows; ++v) {
      const Next& l = level[v];
      if (!l.holds() && !l.sets() && !l.clears())
        return refuse(body, "the primitive `" + name + "`", "it inverts its state as long as its inputs stay");
      const Next& e = edge[v];
      if (clock != kNone32 && ((v >> clock) & 1) != negative && !l.holds())
        for (int q = 0; q < 2; ++q)
          if (e.at[q] != 'x' && e.at[q] != (l.sets() ? '1' : '0'))
            return refuse(body, "the primitive `" + name + "`", "a clock edge acts against its set or reset");
    }
  }
  for (const std::vector<Sig>& t : terminals(scope, terms, 1, count)) {
    const std::vector<Sig> ins(t.begin() + 1, t.end());
    const Sig all = net.concat(ins);
    const Chunk to = net.of(t[0])[0];
    const uint32_t obj = net.wires[to.wire].obj;
    if (obj == kNone32) continue;
    Driver d;
    d.obj = obj, d.lo = net.wires[to.wire].elem * decl(obj).width + to.lo, d.node = body;
    net.node = body;
    if (!u.sequential) {
      d.val = net.lut(all, table);
      drive(std::move(d));
      continue;
    }
    if (u.hasInitial) {
      auto [it, fresh] = initVal.emplace(obj, LogicVec());
      if (fresh) it->second = LogicVec::filled(totalWidth(obj), Bit::X);
      it->second.setBit(d.lo, u.initial);
    }
    std::string sets(rows, '0'), clears(rows, '0');
    for (uint32_t v = 0; v < rows; ++v)
      sets[v] = level[v].sets() ? '1' : '0', clears[v] = level[v].clears() ? '1' : '0';
    Cell c;
    c.node = body;
    c.y = t[0];
    if (clock == kNone32) {
      std::string on(rows, '0');
      for (uint32_t v = 0; v < rows; ++v)
        on[v] = level[v].holds() ? '0' : '1', sets[v] = level[v].holds() ? 'x' : sets[v];
      c.op = Op::Dlatch;
      c.in[0] = net.lut(all, on), c.in[1] = net.lut(all, sets);
      d.kind = Driver::Latch;
    } else {
      // After the edge the clock is at its new value; the table may look at the old state.
      std::string data(size_t(rows) * 2, 'x');
      for (uint32_t v = 0; v < rows; ++v)
        for (int q = 0; q < 2; ++q)
          if (((v >> clock) & 1) != negative) data[v + (q ? rows : 0)] = edge[v].at[q];
      const Sig set = net.lut(all, sets), clear = net.lut(all, clears);
      c.op = Op::Dff;
      if (negative) c.flags = F_ClkLow;
      c.in[0] = ins[clock];
      c.in[1] = net.lut(net.concat({all, t[0]}), data);
      const bool anySet = !net.isConst(set), anyClear = !net.isConst(clear);
      if (anySet && anyClear)
        c.op = Op::Dffsr, c.in[3] = set, c.in[4] = clear;
      else if (anySet || anyClear)
        c.op = Op::Adff, c.in[3] = anySet ? set : clear, c.in[4] = net.bit(anySet);
      d.kind = Driver::Register;
    }
    d.val = c.y;
    d.cell = net.addCell(c);
    drive(std::move(d));
  }
}

}  // namespace vams::rtlil
