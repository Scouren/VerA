// Contributions that are infinite or NaN at every point (LRM 7.3.2.1).
#include <cmath>

#include "lowering.h"
#include "vams/base/int_semantics.h"

namespace vams {

// LRM 7.3.2.1: a contribution shall not be infinite or NaN; one that is at every point is
// refused here (a constant, or a variable assigned one, through + - * /). An infinity or
// NaN operand of + - * absorbs the other operand, as does the numerator of a quotient.
// Only a contribution every evaluation makes: one in a block on every path from the entry
// to the return (a guarded one may never be taken where it would be infinite).
void refuseNonFiniteContributions(const AmirModule& m, const Ast& ast, Arena& arena, DiagSink& diags) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size());
  // Forward over the values (an operand stands before its use): is it a number computed
  // from constants, and is it never finite?
  enum : uint8_t { kNumber = 1, kNeverFinite = 2 };
  uint8_t* state = arena.array<uint8_t>(n + 1);
  double* number = arena.array<double>(n + 1);
  uint8_t anyNeverFinite = 0;
  state[n] = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = insts[i];
    const AOp op = static_cast<AOp>(in.op);
    uint8_t s = 0;
    if (in.type == Type::Real || in.type == Type::Integer) {
      auto operand = [&](uint32_t v) {
        return v < i ? v : n;
      };
      switch (op) {
        case AOp::Const:
          number[i] = m.consts[in.a];
          s = kNumber;
          break;
        case AOp::Neg:
        case AOp::IntToReal: {
          const uint32_t a = operand(in.a);
          s = state[a] & (op == AOp::Neg ? kNumber | kNeverFinite : kNumber);
          if (s & kNumber) number[i] = evalArith(op, in.type, number[a], 0.0);
          break;
        }
        case AOp::Add:
        case AOp::Sub:
        case AOp::Mul:
        case AOp::Div: {
          const uint32_t a = operand(in.a), b = operand(in.b);
          s = static_cast<uint8_t>((state[a] & state[b] & kNumber) |
                                   ((op == AOp::Div ? state[a] : state[a] | state[b]) & kNeverFinite));
          if (s & kNumber) number[i] = evalArith(op, in.type, number[a], number[b]);
          break;
        }
        case AOp::Select: s = state[operand(in.b)] & state[operand(in.c)] & kNeverFinite; break;
        case AOp::Phi: s = state[operand(in.a)] & state[operand(in.b)] & kNeverFinite; break;
        default: break;
      }
      if (s & kNumber) s = static_cast<uint8_t>(kNumber | (std::isfinite(number[i]) ? 0 : kNeverFinite));
      if (in.type == Type::Integer) s &= kNumber;
    }
    state[i] = s;
    anyNeverFinite |= s;
  }
  if (!(anyNeverFinite & kNeverFinite)) return;

  const auto& blocks = m.body.blocks;
  if (blocks.size() > 256) return;
  auto always = [&](uint32_t skip) {  // the return cannot be reached from the entry without block `skip`
    if (skip == 0) return true;
    std::vector<uint8_t> seen(blocks.size(), 0);
    std::vector<uint32_t> work{0};
    seen[0] = 1;
    while (!work.empty()) {
      uint32_t bk = work.back();
      work.pop_back();
      if (blocks[bk].count == 0) continue;
      if (static_cast<AOp>(insts[blocks[bk].first + blocks[bk].count - 1].op) == AOp::Ret) return false;
      uint32_t next[2];
      for (int k = ir::successors(m.body, bk, next); k-- > 0;)
        if (next[k] < blocks.size() && next[k] != skip && !seen[next[k]]) seen[next[k]] = 1, work.push_back(next[k]);
    }
    return true;
  };
  for (uint32_t bk = 0; bk < blocks.size(); ++bk)
    for (uint32_t i = blocks[bk].first; i < blocks[bk].first + blocks[bk].count; ++i) {
      const ir::Inst& in = insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (op != AOp::ContribFlow && op != AOp::ContribPotential && op != AOp::ContribKeyed) continue;
      if (in.c >= n || !(state[in.c] & kNeverFinite) || !always(bk)) continue;
      uint32_t origin = i < m.body.origin.size() ? m.body.origin[i] : 0;
      const bool known = (state[in.c] & kNumber) != 0;
      diags.report(DiagId::ContribNotFinite, origin ? tokenSpan(ast, NodeId(origin)) : DiagSpan())
          .arg(known && std::isnan(number[in.c]) ? "NaN"
               : known                           ? "infinite"
                                                 : "infinite or NaN")
          .label("the value contributed")
          .note("a contribution must be a finite number (LRM 7.3.2.1)");
    }
}

}  // namespace vams
