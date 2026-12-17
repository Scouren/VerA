// autodiff: forward-mode automatic differentiation on AMIR.
//
// For every contribution C and every net n that some `potential` reads, it emits
//   jac_resist @C, n, dC/dV(n)      the resistive part of the Jacobian
//   jac_react  @C, n, dQ/dV(n)      the reactive part
// Each value carries two tangents per unknown: `r` (ordinary derivative) and `q` (the
// part that went through a ddt). Tangent propagation is linear, so both channels follow
// the same rule; the only special case is ddt(x), which moves x's `r` tangent to `q`.
#include <algorithm>
#include <cmath>

#include "amir_rebuild.h"

namespace vams {
namespace {

// tangent[unknown, instruction] -> id of the tangent value, kNone32 = "no dependence".
class TangentTable {
 public:
  TangentTable(size_t unknowns, size_t insts) : insts_(insts), ids_(unknowns * insts, kNone32) {}
  uint32_t& operator[](size_t unknown, size_t inst) { return ids_[unknown * insts_ + inst]; }

 private:
  size_t insts_;
  std::vector<uint32_t> ids_;
};

struct Tangents {
  AmirBuilder& nb;
  uint32_t zero() const { return kNone32; }   // "no dependence": nothing is emitted for it
  uint32_t orZero(uint32_t t) const { return t == kNone32 ? nb.zero() : t; }
  uint32_t add(uint32_t x, uint32_t y) { return x == kNone32 ? y : y == kNone32 ? x : nb.value(AOp::Add, Type::Real, x, y); }
  uint32_t sub(uint32_t x, uint32_t y) { return y == kNone32 ? x : x == kNone32 ? nb.value(AOp::Neg, Type::Real, y) : nb.value(AOp::Sub, Type::Real, x, y); }
  uint32_t mul(uint32_t t, uint32_t factor) { return t == kNone32 ? kNone32 : nb.value(AOp::Mul, Type::Real, t, factor); }
  uint32_t call(Builtin b, uint32_t x, uint32_t y = kNone32) { return nb.value(AOp::Call, Type::Real, static_cast<uint32_t>(b), x, y); }

  // d f(x, y) / d(argument `arg`), where v = f(x, y).
  // EXTEND(builtin): the derivative of a new Math built-in. Exhaustive on purpose.
  uint32_t builtinDerivative(Builtin b, int arg, uint32_t x, uint32_t y, uint32_t v) {
    auto c = [&](double k) { return nb.constant(k); };
    auto bin = [&](AOp op, uint32_t l, uint32_t r) { return nb.value(op, Type::Real, l, r); };
    // One builder call per statement: C++ leaves the order of argument evaluation open,
    // and instruction numbering must not depend on which compiler built vamsc.
    switch (b) {
      case Builtin::Sin: return call(Builtin::Cos, x);
      case Builtin::Cos: return nb.value(AOp::Neg, Type::Real, call(Builtin::Sin, x));
      case Builtin::Tan: {
        uint32_t one = c(1.0), square = bin(AOp::Mul, v, v);
        return bin(AOp::Add, one, square);
      }
      case Builtin::Tanh: {
        uint32_t one = c(1.0), square = bin(AOp::Mul, v, v);
        return bin(AOp::Sub, one, square);
      }
      case Builtin::Atan: {
        uint32_t one = c(1.0), square = bin(AOp::Mul, x, x);
        uint32_t sum = bin(AOp::Add, one, square);
        return bin(AOp::Div, one, sum);
      }
      case Builtin::Exp:
      case Builtin::Limexp: return v;
      case Builtin::Ln: return bin(AOp::Div, c(1.0), x);
      case Builtin::Log: return bin(AOp::Div, c(1.0 / std::log(10.0)), x);
      case Builtin::Sqrt: return bin(AOp::Div, c(0.5), v);
      case Builtin::Abs: {
        uint32_t zero = c(0.0);
        uint32_t negative = nb.value(AOp::CmpLt, Type::Integer, x, zero);
        uint32_t minusOne = c(-1.0), one = c(1.0);
        return nb.value(AOp::Select, Type::Real, negative, minusOne, one);
      }
      case Builtin::Pow:
        return arg == 0 ? bin(AOp::Mul, y, call(Builtin::Pow, x, bin(AOp::Sub, y, c(1.0)))) : bin(AOp::Mul, v, call(Builtin::Ln, x));
      case Builtin::Min:
      case Builtin::Max: {
        uint32_t firstWins = nb.value(b == Builtin::Min ? AOp::CmpLt : AOp::CmpGt, Type::Integer, x, y);
        uint32_t ifFirst = c(arg == 0 ? 1.0 : 0.0), otherwise = c(arg == 0 ? 0.0 : 1.0);
        return nb.value(AOp::Select, Type::Real, firstWins, ifFirst, otherwise);
      }
      // Not Math-class: never appear as a `call` instruction.
      case Builtin::Ddt:
      case Builtin::Idt:
      case Builtin::Temperature:
      case Builtin::Vt:
      case Builtin::Abstime:
      case Builtin::Count_:
        return nb.zero();
    }
    return nb.zero();
  }

  // Tangent of the instruction `inst` (new id `v`, operands already remapped to A/B/C),
  // given the tangents ta/tb/tc of its operands. EXTEND(amir-op): derivative rule of a new op.
  uint32_t of(const ir::Inst& inst, uint32_t v, uint32_t A, uint32_t B, uint32_t C, uint32_t ta, uint32_t tb, uint32_t tc) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Phi:
        return ta == kNone32 && tb == kNone32 ? kNone32 : nb.value(AOp::Phi, Type::Real, orZero(ta), orZero(tb));
      case AOp::Neg: return ta == kNone32 ? kNone32 : nb.value(AOp::Neg, Type::Real, ta);
      case AOp::IntToReal:
      case AOp::Mod: return ta;
      case AOp::Add: return add(ta, tb);
      case AOp::Sub: return sub(ta, tb);
      case AOp::Mul: {   // one builder call per statement (see builtinDerivative)
        uint32_t left = mul(ta, B), right = mul(tb, A);
        return add(left, right);
      }
      case AOp::Div: {   // v = A / B  =>  dv = (dA - v dB) / B
        uint32_t num = sub(ta, mul(tb, v));
        return num == kNone32 ? kNone32 : nb.value(AOp::Div, Type::Real, num, B);
      }
      case AOp::Pow:
      {
        uint32_t left = ta == kNone32 ? kNone32 : mul(ta, builtinDerivative(Builtin::Pow, 0, A, B, v));
        uint32_t right = tb == kNone32 ? kNone32 : mul(tb, builtinDerivative(Builtin::Pow, 1, A, B, v));
        return add(left, right);
      }
      case AOp::Select:   // operands: condition A, then B, else C
        return tb == kNone32 && tc == kNone32 ? kNone32 : nb.value(AOp::Select, Type::Real, A, orZero(tb), orZero(tc));
      case AOp::Call: {   // operands: built-in A, first argument B, second argument C
        Builtin bi = static_cast<Builtin>(inst.a);
        uint32_t left = tb == kNone32 ? kNone32 : mul(tb, builtinDerivative(bi, 0, B, C, v));
        uint32_t right = tc == kNone32 ? kNone32 : mul(tc, builtinDerivative(bi, 1, B, C, v));
        return add(left, right);
      }
      // No dependence on the unknowns: leaves, piecewise-constant results, non-values.
      // Listed one by one (no `default`) so that a new op forces a decision here.
      case AOp::Const:
      case AOp::Param:
      case AOp::SysQuery:
      case AOp::LogNot:
      case AOp::BitNot:
      case AOp::RealToInt:
      case AOp::CmpLt:
      case AOp::CmpLe:
      case AOp::CmpGt:
      case AOp::CmpGe:
      case AOp::CmpEq:
      case AOp::CmpNe:
      case AOp::LogAnd:
      case AOp::LogOr:
      case AOp::BitAnd:
      case AOp::BitOr:
      case AOp::BitXor:
      case AOp::Potential:   // handled by the caller (it is where tangents start)
      case AOp::Ddt:         // handled by the caller (moves a tangent between channels)
      case AOp::Br:
      case AOp::CondBr:
      case AOp::Ret:
      case AOp::ContribFlow:
      case AOp::ContribPotential:
      case AOp::JacResist:
      case AOp::JacReact:
      // Interpreter-only ops (amirKernelGap): the kernels do not compile them, and the
      // reference interpreter differentiates them itself, so nothing is emitted here.
      case AOp::FlowUnknown:
      case AOp::FlowProbe:
      case AOp::Arg:
      case AOp::SysTask:
      case AOp::Count_:
      case AOp::None_:
        return kNone32;
    }
    std::unreachable();
  }
};

}  // namespace

void runAutoDiff(AmirModule& m, PassContext&) {
  // The unknowns: every net some `potential` reads.
  std::vector<uint32_t> nets;
  for (const ir::Inst& inst : m.body.insts)
    if (static_cast<AOp>(inst.op) == AOp::Potential)
      for (uint32_t n : {inst.a, inst.b})
        if (n != kNone32 && !std::ranges::contains(nets, n)) nets.push_back(n);
  std::ranges::sort(nets);

  size_t unknowns = nets.size();
  TangentTable r(unknowns, m.body.insts.size()), q(unknowns, m.body.insts.size());   // resistive and reactive channels

  rebuildAmir(m, [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t id, const std::vector<uint32_t>& remap) {
    const ir::Inst& inst = old.body.insts[i];
    const ir::OpInfo& oi = kAmirOps[inst.op];
    AOp op = static_cast<AOp>(inst.op);
    Tangents t{nb};
    auto isValue = [](ir::Operand k, uint32_t v) { return (k == ir::Operand::V || k == ir::Operand::O) && v != kNone32; };
    uint32_t A = isValue(oi.a, inst.a) ? remap[inst.a] : kNone32;
    uint32_t B = isValue(oi.b, inst.b) ? remap[inst.b] : kNone32;
    uint32_t C = isValue(oi.c, inst.c) ? remap[inst.c] : kNone32;
    for (size_t u = 0; u < unknowns; ++u) {
      auto tan = [&](TangentTable& channel, ir::Operand k, uint32_t v) { return isValue(k, v) ? channel[u, v] : kNone32; };
      switch (op) {
        case AOp::Potential: {
          double sign = (inst.a == nets[u] ? 1.0 : 0.0) - (inst.b == nets[u] ? 1.0 : 0.0);
          if (sign != 0.0) r[u, i] = nb.constant(sign);
          break;
        }
        case AOp::Ddt:
          q[u, i] = r[u, inst.a];   // d/dt: the resistive tangent of the operand becomes reactive
          break;
        case AOp::ContribFlow:
        case AOp::ContribPotential:
          if (r[u, inst.c] != kNone32) nb.effect(AOp::JacResist, id, nets[u], r[u, inst.c], old.body.origin[i]);
          if (q[u, inst.c] != kNone32) nb.effect(AOp::JacReact, id, nets[u], q[u, inst.c], old.body.origin[i]);
          break;
        default:
          if (!(oi.flags & ir::Pure)) break;
          r[u, i] = t.of(inst, id, A, B, C, tan(r, oi.a, inst.a), tan(r, oi.b, inst.b), tan(r, oi.c, inst.c));
          q[u, i] = t.of(inst, id, A, B, C, tan(q, oi.a, inst.a), tan(q, oi.b, inst.b), tan(q, oi.c, inst.c));
          break;
      }
    }
  });
}

}  // namespace vams
