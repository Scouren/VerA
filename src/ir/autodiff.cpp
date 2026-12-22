// autodiff: forward-mode automatic differentiation on AMIR.
//
// For every contribution C and every net n that some `potential` reads, it emits
//   jac_resist @C, n, dC/dV(n)      the resistive part of the Jacobian
//   jac_react  @C, n, dQ/dV(n)      the reactive part
// Each value carries two tangents per unknown: `r` (ordinary derivative) and `q` (the
// part that went through a ddt). Tangent propagation is linear, so both channels follow
// the same rule; the only special case is ddt(x), which moves x's `r` tangent to `q`.
//
// Exactness. Values are never rewritten here; a tangent follows one fixed formula per
// operation (the table below). A derivative that is structurally zero is not an
// instruction at all (kNone32, "no dependence"), so nothing here relies on folding
// `x * 0` or `x + 0`, which the simplifier may not do. Every instruction the pass
// creates carries ir::kTangent: the back end may contract exactly those into fused
// multiply-adds.
//
//   a + b, a - b     da + db, da - db
//   a * b            da * b + db * a
//   a / b = v        (da - db * v) * (1 / b)       one reciprocal for all unknowns
//   a % b            da - db * trunc(a / b)
//   pow(x, y) = v    dx * sx + dy * sy, from the one power v that is already there:
//                      sx = y * v / x     (x != 0; at x == 0: 1 if y == 1, else 0)
//                      sy = v * ln(x)     (x > 0, else 0)
//                    a slope that is not finite counts as 0; for the constant y == 2
//                    sx is 2 * x
//   sqrt(x) = v      dx * (0.5 / v)                0 unless v > 0
//   exp, limexp      dx * v                        ln: dx * (1 / x)     log: dx * ((1 / ln 10) / x)
//   sin, cos         dx * cos(x), dx * -sin(x)     tan: dx * (1 + v * v)
//   tanh, atan       dx * (1 - v * v), dx * (1 / (1 + x * x))
//   abs              dx * (x < 0 ? -1 : 1)
//   min, max         the tangent of the operand the value came from (same comparison)
//   select, phi      the same choice between the tangents
#include <algorithm>
#include <cmath>
#include <limits>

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

// One builder call per statement throughout: C++ leaves the order of argument
// evaluation open, and instruction numbering must not depend on which compiler built
// vamsc.
struct Tangents {
  AmirBuilder& nb;
  // One Tangents per instruction. What does not depend on the unknown (the slope of a
  // built-in with respect to each argument, the reciprocal of a divisor) is made once
  // and reused for every unknown and both channels.
  uint32_t shared[2] = {kNone32, kNone32};
  template <class Make>
  uint32_t once(int slot, Make&& make) {
    if (shared[slot] == kNone32) shared[slot] = make();
    return shared[slot];
  }

  // Everything created here exists only for a derivative: ir::kTangent.
  uint32_t tv(AOp op, uint32_t a, uint32_t b = kNone32, uint32_t c = kNone32) { return nb.value(op, Type::Real, a, b, c, 0, ir::kTangent); }
  uint32_t test(AOp op, uint32_t a, uint32_t b) { return nb.value(op, Type::Integer, a, b, kNone32, 0, ir::kTangent); }
  uint32_t call(Builtin b, uint32_t x) { return nb.value(AOp::Call, Type::Real, static_cast<uint32_t>(b), x, kNone32, 0, ir::kTangent); }

  uint32_t zero() const { return kNone32; }   // "no dependence": nothing is emitted for it
  uint32_t orZero(uint32_t t) const { return t == kNone32 ? nb.zero() : t; }
  uint32_t add(uint32_t x, uint32_t y) { return x == kNone32 ? y : y == kNone32 ? x : tv(AOp::Add, x, y); }
  uint32_t sub(uint32_t x, uint32_t y) { return y == kNone32 ? x : x == kNone32 ? tv(AOp::Neg, y) : tv(AOp::Sub, x, y); }
  uint32_t mul(uint32_t t, uint32_t factor) { return t == kNone32 ? kNone32 : tv(AOp::Mul, t, factor); }

  // `slope` if it is finite, else 0: an infinite or NaN slope never reaches the Jacobian.
  uint32_t finiteOrZero(uint32_t slope, uint32_t alsoRequire = kNone32) {
    uint32_t magnitude = call(Builtin::Abs, slope);
    uint32_t infinity = nb.constant(std::numeric_limits<double>::infinity());
    uint32_t finite = test(AOp::CmpLt, magnitude, infinity);   // false for NaN as well
    uint32_t usable = alsoRequire == kNone32 ? finite : test(AOp::LogAnd, alsoRequire, finite);
    return tv(AOp::Select, usable, slope, nb.zero());
  }

  // d pow(x, y) / dx with v = pow(x, y) already computed: y * v / x, so that a power
  // costs one call to pow, not two. At x == 0 that quotient is 0 / 0; the slope there is
  // y * pow(0, y - 1): 1 for y == 1, 0 for y > 1, and not finite (so: 0) for y < 1.
  uint32_t powSlopeBase(uint32_t x, uint32_t y, uint32_t v) {
    double exponent = 0;
    if (nb.isConst(y, &exponent) && exponent == 2.0) return tv(AOp::Mul, y, x);   // y * pow(x, 1), exactly
    uint32_t scaled = tv(AOp::Mul, y, v);
    uint32_t quotient = tv(AOp::Div, scaled, x);
    uint32_t awayFromZero = finiteOrZero(quotient);
    uint32_t one = nb.constant(1.0);
    uint32_t linear = test(AOp::CmpEq, y, one);
    uint32_t atZero = tv(AOp::Select, linear, one, nb.zero());
    return tv(AOp::Select, x, awayFromZero, atZero);   // a select tests its condition against zero: `x != 0`
  }
  // d pow(x, y) / dy = v * ln(x), which exists for x > 0 only.
  uint32_t powSlopeExponent(uint32_t x, uint32_t v) {
    uint32_t log = call(Builtin::Ln, x);
    uint32_t slope = tv(AOp::Mul, v, log);
    uint32_t positive = test(AOp::CmpGt, x, nb.zero());
    return finiteOrZero(slope, positive);
  }

  // d f(x, y) / d(argument `arg`), where v = f(x, y): what the tangent of that argument
  // is multiplied by. EXTEND(builtin): the derivative of a new Math built-in. Exhaustive
  // on purpose.
  uint32_t builtinDerivative(Builtin b, int arg, uint32_t x, uint32_t y, uint32_t v) {
    switch (b) {
      case Builtin::Sin: return call(Builtin::Cos, x);
      case Builtin::Cos: {
        uint32_t sine = call(Builtin::Sin, x);
        return tv(AOp::Neg, sine);
      }
      case Builtin::Tan: {
        uint32_t one = nb.constant(1.0), square = tv(AOp::Mul, v, v);
        return tv(AOp::Add, one, square);
      }
      case Builtin::Tanh: {
        uint32_t one = nb.constant(1.0), square = tv(AOp::Mul, v, v);
        return tv(AOp::Sub, one, square);
      }
      case Builtin::Atan: {
        uint32_t one = nb.constant(1.0), square = tv(AOp::Mul, x, x);
        uint32_t sum = tv(AOp::Add, one, square);
        return tv(AOp::Div, one, sum);
      }
      case Builtin::Exp:
      case Builtin::Limexp: return v;
      case Builtin::Ln: {
        uint32_t one = nb.constant(1.0);
        return tv(AOp::Div, one, x);
      }
      case Builtin::Log: {
        uint32_t scale = nb.constant(1.0 / std::log(10.0));
        return tv(AOp::Div, scale, x);
      }
      case Builtin::Sqrt: {   // 0.5 / v is infinite at v == 0 and NaN below it: the slope is 0 unless v > 0
        uint32_t half = nb.constant(0.5);
        uint32_t steep = tv(AOp::Div, half, v);
        uint32_t positive = test(AOp::CmpGt, v, nb.zero());
        return tv(AOp::Select, positive, steep, nb.zero());
      }
      case Builtin::Abs: {
        uint32_t positive = test(AOp::CmpGt, x, nb.zero());   // abs(x) = x > 0 ? x : -x: the -x arm at zero
        uint32_t minusOne = nb.constant(-1.0), one = nb.constant(1.0);
        return tv(AOp::Select, positive, one, minusOne);
      }
      case Builtin::Pow: return arg == 0 ? powSlopeBase(x, y, v) : powSlopeExponent(x, v);
      case Builtin::Min:
      case Builtin::Max: {   // 1 for the operand the value came from, 0 for the other
        // (builtinTangent selects between the two tangents with this comparison instead of multiplying)
        uint32_t firstWins = test(b == Builtin::Min ? AOp::CmpLt : AOp::CmpGt, x, y);
        return arg == 0 ? firstWins : nb.value(AOp::LogNot, Type::Integer, firstWins, kNone32, kNone32, 0, ir::kTangent);
      }
      // Not Math-class: never appear as a `call` instruction.
#include "vams/sema/builtin_non_math_cases.inc"
        return nb.zero();
    }
    return nb.zero();
  }

  // d f / d(argument `arg`) of a MathN built-in (v = its value), or kNone32 for a
  // piecewise-constant one (floor, ceil, $rtoi, $clog2).
  uint32_t mathNSlope(Builtin b, int arg, uint32_t x, uint32_t y, uint32_t v) {
    uint32_t one = nb.constant(1.0);
    auto sq = [&](uint32_t a) { return tv(AOp::Mul, a, a); };
    auto inv = [&](uint32_t a) { return tv(AOp::Div, one, a); };
    auto half = [&](uint32_t a) { return tv(AOp::Mul, nb.constant(0.5), a); };
    switch (b) {
      case Builtin::Sinh: return half(tv(AOp::Add, call(Builtin::Exp, x), call(Builtin::Exp, tv(AOp::Neg, x))));   // cosh
      case Builtin::Cosh: return half(tv(AOp::Sub, call(Builtin::Exp, x), call(Builtin::Exp, tv(AOp::Neg, x))));   // sinh
      case Builtin::Asin: return finiteOrZero(inv(call(Builtin::Sqrt, tv(AOp::Sub, one, sq(x)))));
      case Builtin::Acos: return finiteOrZero(tv(AOp::Neg, inv(call(Builtin::Sqrt, tv(AOp::Sub, one, sq(x))))));
      case Builtin::Asinh: return inv(call(Builtin::Sqrt, tv(AOp::Add, sq(x), one)));
      case Builtin::Acosh: return finiteOrZero(inv(call(Builtin::Sqrt, tv(AOp::Sub, sq(x), one))));
      case Builtin::Atanh: return finiteOrZero(inv(tv(AOp::Sub, one, sq(x))));
      case Builtin::Ln1p: return finiteOrZero(inv(tv(AOp::Add, one, x)));
      case Builtin::Expm1: return call(Builtin::Exp, x);
      case Builtin::Atan2: {   // atan2(y = x, x = y): d/dfirst = second / r2, d/dsecond = -first / r2
        uint32_t r2 = tv(AOp::Add, sq(x), sq(y));
        return finiteOrZero(arg == 0 ? tv(AOp::Div, y, r2) : tv(AOp::Neg, tv(AOp::Div, x, r2)));
      }
      case Builtin::Hypot: return finiteOrZero(tv(AOp::Div, arg == 0 ? x : y, v));
      case Builtin::Itor: return one;
      default: return kNone32;
    }
  }

  // Tangent of v = f(x, y), given the tangents tx, ty of its arguments.
  uint32_t builtinTangent(Builtin b, uint32_t x, uint32_t y, uint32_t v, uint32_t tx, uint32_t ty) {
    if (tx == kNone32 && ty == kNone32) return kNone32;
    if (b == Builtin::Min || b == Builtin::Max) {   // the conditional form: value and tangent come from the same operand
      uint32_t firstWins = once(0, [&] { return builtinDerivative(b, 0, x, y, v); });
      uint32_t first = orZero(tx), second = orZero(ty);
      return tv(AOp::Select, firstWins, first, second);
    }
    uint32_t left = kNone32, right = kNone32;
    if (tx != kNone32) {
      uint32_t slope = once(0, [&] { return builtinDerivative(b, 0, x, y, v); });
      left = mul(tx, slope);
    }
    if (ty != kNone32) {   // for pow: only an exponent that moves with the solve pays for the ln
      uint32_t slope = once(1, [&] { return builtinDerivative(b, 1, x, y, v); });
      right = mul(ty, slope);
    }
    return add(left, right);
  }

  // Tangent of the instruction `inst` (new id `v`, operands already remapped to A/B/C),
  // given the tangents ta/tb/tc of its operands. EXTEND(amir-op): derivative rule of a new op.
  uint32_t of(const ir::Inst& inst, uint32_t v, uint32_t A, uint32_t B, uint32_t C, uint32_t ta, uint32_t tb, uint32_t tc) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Phi: {
        if (ta == kNone32 && tb == kNone32) return kNone32;
        uint32_t first = orZero(ta), second = orZero(tb);
        return tv(AOp::Phi, first, second);
      }
      case AOp::Neg: return ta == kNone32 ? kNone32 : tv(AOp::Neg, ta);
      case AOp::IntToReal: return ta;
      case AOp::Mod: {   // fmod(A, B) = A - B * trunc(A / B), and trunc is piecewise constant
        if (tb == kNone32) return ta;
        uint32_t whole = once(0, [&] { return nb.value(AOp::Div, Type::Integer, A, B, kNone32, 0, ir::kTangent); });   // an Integer division truncates
        uint32_t scaled = mul(tb, whole);
        return sub(ta, scaled);
      }
      case AOp::Add: return add(ta, tb);
      case AOp::Sub: return sub(ta, tb);
      case AOp::Mul: {
        uint32_t left = mul(ta, B), right = mul(tb, A);
        return add(left, right);
      }
      case AOp::Div: {   // v = A / B  =>  dv = (dA - dB * v) * (1 / B)
        if (inst.type == Type::Integer) return kNone32;   // truncated: piecewise constant
        uint32_t scaled = mul(tb, v);
        uint32_t numerator = sub(ta, scaled);
        if (numerator == kNone32) return kNone32;
        // The value v stays the IEEE quotient. Its tangents share one reciprocal, so a
        // division costs one divide however many unknowns there are, and none per
        // iteration when the divisor is known at set-up time.
        uint32_t reciprocal = once(0, [&] {
          uint32_t one = nb.constant(1.0);
          return tv(AOp::Div, one, B);
        });
        return tv(AOp::Mul, numerator, reciprocal);
      }
      case AOp::Pow: return builtinTangent(Builtin::Pow, A, B, v, ta, tb);
      case AOp::Select: {   // operands: condition A, then B, else C
        if (tb == kNone32 && tc == kNone32) return kNone32;
        uint32_t first = orZero(tb), second = orZero(tc);
        return tv(AOp::Select, A, first, second);
      }
      case AOp::Call:   // operands: built-in A, first argument B, second argument C
        return builtinTangent(static_cast<Builtin>(inst.a), B, C, v, tb, tc);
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
      case AOp::Shl:       // Type::Long: integers, no tangent
      case AOp::LShr:
      case AOp::AShr:
      case AOp::Cvt:       // an integer on one side
      case AOp::Bitcast:   // the bits of a real are no differentiable function of it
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
      case AOp::ContribKeyed:
      case AOp::FlowProbeKeyed:
      case AOp::ContribIndirect:
      case AOp::CallN:
      case AOp::CallOp:
      case AOp::Load:
      case AOp::Store:
      case AOp::Arg:
      case AOp::SysTask:
      case AOp::ParamIn:      // set-up code (AmirModule::setup): no unknowns there
      case AOp::ParamSet:
      case AOp::ParamCheck:
      case AOp::Count_:
      case AOp::None_:
        return kNone32;
    }
    std::unreachable();
  }
};

}  // namespace

void runAutoDiff(AmirModule& m, PassContext& ctx) {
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
    // The tangent follows the value: where the simplifier replaced the instruction by a
    // constant or by one of its operands (x * 1, pow(x, 1), a select on a constant), the
    // derivative is none, or that operand's. Together with "a tangent that is the
    // constant 0 is no dependence" below, this keeps structural zeros structural without
    // ever folding `t * 0`.
    bool pure = (oi.flags & ir::Pure) != 0 && op != AOp::Potential && op != AOp::Ddt;
    if (pure && nb.isConst(id)) return;
    int follows = id == A ? 0 : id == B ? 1 : id == C ? 2 : -1;
    for (size_t u = 0; u < unknowns; ++u) {
      auto tangent = [&](TangentTable& channel) -> uint32_t {
        auto tan = [&](ir::Operand k, uint32_t v) { return isValue(k, v) ? channel[u, v] : kNone32; };
        uint32_t ta = tan(oi.a, inst.a), tb = tan(oi.b, inst.b), tc = tan(oi.c, inst.c);
        if (ta == kNone32 && tb == kNone32 && tc == kNone32) return kNone32;
        if (follows >= 0) return follows == 0 ? ta : follows == 1 ? tb : tc;
        uint32_t result = t.of(inst, id, A, B, C, ta, tb, tc);
        double constant = 1.0;
        return nb.isConst(result, &constant) && constant == 0.0 ? kNone32 : result;   // identically zero
      };
      switch (op) {
        case AOp::Potential: {
          double sign = (inst.a == nets[u] ? 1.0 : 0.0) - (inst.b == nets[u] ? 1.0 : 0.0);
          if (sign != 0.0) r[u, i] = nb.constant(sign);
          break;
        }
        case AOp::Ddt:
          q[u, i] = r[u, inst.a];   // d/dt: the resistive tangent of the operand becomes reactive
          break;
        case AOp::CallN: {   // a MathN function (sinh, atan2, ...): its slopes in Math-class ops
          Builtin b = static_cast<Builtin>(inst.a);
          if (!isPureMath(b)) break;
          std::vector<uint32_t> args;
          for (uint32_t cell = inst.b; cell != kNone32 && cell < old.body.insts.size() && args.size() < 3; cell = old.body.insts[cell].b) args.push_back(old.body.insts[cell].a);
          if (args.empty() || args.size() > 2 || std::ranges::contains(args, kNone32)) break;
          for (TangentTable* channel : {&r, &q}) {
            uint32_t tx = (*channel)[u, args[0]], ty = args.size() > 1 ? (*channel)[u, args[1]] : kNone32;
            if (tx == kNone32 && ty == kNone32) continue;
            uint32_t x = remap[args[0]], y = args.size() > 1 ? remap[args[1]] : kNone32;
            uint32_t result = kNone32;
            if (tx != kNone32)
              if (uint32_t slope = t.mathNSlope(b, 0, x, y, id); slope != kNone32) result = t.mul(tx, slope);
            if (ty != kNone32)
              if (uint32_t slope = t.mathNSlope(b, 1, x, y, id); slope != kNone32) result = t.add(result, t.mul(ty, slope));
            (*channel)[u, i] = result;
          }
          break;
        }
        case AOp::ContribFlow:
        case AOp::ContribPotential:
          if (r[u, inst.c] != kNone32) nb.effect(AOp::JacResist, id, nets[u], r[u, inst.c], old.body.origin[i]);
          if (q[u, inst.c] != kNone32) nb.effect(AOp::JacReact, id, nets[u], q[u, inst.c], old.body.origin[i]);
          break;
        default:
          if (!pure) break;
          r[u, i] = tangent(r);
          q[u, i] = tangent(q);
          break;
      }
    }
  }, ctx.fp);
}

}  // namespace vams
