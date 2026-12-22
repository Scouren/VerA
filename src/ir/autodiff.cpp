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
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include "amir_rebuild.h"
#include "vams/base/arena.h"
#include "vams_gm.h"

namespace vams {
namespace {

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
        uint32_t scale = nb.constant(1.0 / vams_gm_log(10.0));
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

namespace {
// Per op: which slots hold a value a tangent can come from (V or O operands), and
// whether the instruction is differentiated by Tangents::of.
enum : uint8_t { kValueA = 1, kValueB = 2, kValueC = 4, kByRule = 8 };
constexpr auto kDiff = [] {
  std::array<uint8_t, idx(AOp::Count_)> t{};
  auto value = [](ir::Operand k) { return k == ir::Operand::V || k == ir::Operand::O; };
  for (size_t i = 0; i < t.size(); ++i) {
    const ir::OpInfo& oi = kAmirOps[i];
    bool rule = (oi.flags & ir::Pure) != 0 && i != idx(AOp::Potential) && i != idx(AOp::Ddt);
    t[i] = static_cast<uint8_t>((value(oi.a) ? kValueA : 0) | (value(oi.b) ? kValueB : 0) | (value(oi.c) ? kValueC : 0) | (rule ? kByRule : 0));
  }
  return t;
}();

// The tangents of every instruction: channel 2 * u is the resistive tangent for unknown
// u, channel 2 * u + 1 the reactive one. Row i of `mask` has a bit per channel in which
// instruction i depends on the unknown, and only those entries of row i of `ids` mean
// anything. Most values depend on few unknowns or none, so the work per instruction is
// that of its set bits: an instruction without any costs one test, whatever the size of
// the system.
struct TangentTable {
  size_t channels, words;
  uint64_t* masks;
  uint32_t* ids;
  uint64_t* mask(size_t inst) { return masks + inst * words; }
  uint32_t* row(size_t inst) { return ids + inst * channels; }
  uint32_t get(size_t inst, size_t channel) {
    // All ones (kNone32) where the bit is clear.
    return row(inst)[channel] | (static_cast<uint32_t>(mask(inst)[channel >> 6] >> (channel & 63) & 1) - 1);
  }
  void set(size_t inst, size_t channel, uint32_t id) {
    row(inst)[channel] = id;
    mask(inst)[channel >> 6] |= uint64_t(id != kNone32) << (channel & 63);
  }
};
}  // namespace

void differentiate(const AmirModule& m, AmirModule& out, FpModel fp) {
  static thread_local Arena arena;
  arena.reset();
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());

  // The unknowns: every net some `potential` reads, in the order of the nets.
  uint32_t numNets = static_cast<uint32_t>(m.nets.size()), potentials = 0;
  for (const ir::Inst& inst : m.body.insts) potentials += static_cast<AOp>(inst.op) == AOp::Potential;
  uint8_t* reads = arena.array<uint8_t>(numNets + 1);   // [numNets]: ground
  std::memset(reads, 0, numNets + 1);
  uint32_t* nets = arena.array<uint32_t>(numNets);
  uint32_t* unknownOf = arena.array<uint32_t>(numNets + 1);
  uint32_t unknowns = 0;
  if (potentials != 0) {
    for (const ir::Inst& inst : m.body.insts)
      if (static_cast<AOp>(inst.op) == AOp::Potential) reads[std::min(inst.a, numNets)] = reads[std::min(inst.b, numNets)] = 1;
    for (uint32_t net = 0; net < numNets; ++net) {
      nets[unknowns] = net;
      unknownOf[net] = unknowns;
      unknowns += reads[net];
    }
  }

  TangentTable t{2 * size_t(unknowns), (2 * size_t(unknowns) + 63) / 64, nullptr, nullptr};
  t.masks = arena.array<uint64_t>((size_t(n) + 1) * t.words);
  t.ids = arena.array<uint32_t>((size_t(n) + 1) * t.channels);   // not initialised: the masks say what is there
  if (t.words != 0) std::memset(t.mask(n), 0, t.words * sizeof(uint64_t));   // row n: a slot without a value
  constexpr uint64_t kResistive = 0x5555555555555555ull;   // the even channels

  auto after = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t id, const uint32_t* remap) {
    if (unknowns == 0) return;
    const ir::Inst& inst = old.body.insts[i];
    const AOp op = static_cast<AOp>(inst.op);
    const uint32_t kind = kDiff[inst.op];
    const uint32_t ia = kind & kValueA ? std::min(inst.a, n) : n, ib = kind & kValueB ? std::min(inst.b, n) : n, ic = kind & kValueC ? std::min(inst.c, n) : n;
    uint64_t* own = t.mask(i);
    if (kind & kByRule) {
      const uint64_t *ma = t.mask(ia), *mb = t.mask(ib), *mc = t.mask(ic);
      uint64_t any = 0;
      for (size_t w = 0; w < t.words; ++w) any |= ma[w] | mb[w] | mc[w];
      std::memset(own, 0, t.words * sizeof(uint64_t));
      // The tangent follows the value: where the simplifier replaced the instruction by a
      // constant or by one of its operands (x * 1, pow(x, 1), a select on a constant), the
      // derivative is none, or that operand's. Together with "a tangent that is the
      // constant 0 is no dependence" below, this keeps structural zeros structural without
      // ever folding `t * 0`.
      if (any == 0 || nb.isConst(id)) return;
      const uint32_t A = remap[ia], B = remap[ib], C = remap[ic];
      const uint32_t follows = id == A ? ia : id == B ? ib : id == C ? ic : kNone32;
      Tangents rule{nb};
      for (size_t w = 0; w < t.words; ++w)
        for (uint64_t bits = ma[w] | mb[w] | mc[w]; bits != 0; bits &= bits - 1) {
          const size_t channel = w * 64 + static_cast<size_t>(std::countr_zero(bits));
          if (follows != kNone32) {
            t.set(i, channel, t.get(follows, channel));
            continue;
          }
          uint32_t result = rule.of(inst, id, A, B, C, t.get(ia, channel), t.get(ib, channel), t.get(ic, channel));
          double constant = 1.0;
          if (nb.isConst(result, &constant) && constant == 0.0) result = kNone32;   // identically zero
          t.set(i, channel, result);
        }
      return;
    }
    std::memset(own, 0, t.words * sizeof(uint64_t));
    switch (op) {
      case AOp::Potential: {   // d V(p, n) / d V(p) = 1, / d V(n) = -1, in the order of the unknowns
        if (inst.a == inst.b) break;
        auto seed = [&](uint32_t net, double sign) {
          if (net != kNone32) t.set(i, 2 * size_t(unknownOf[net]), nb.constant(sign));
        };
        if (inst.a < inst.b) seed(inst.a, 1.0), seed(inst.b, -1.0);
        else seed(inst.b, -1.0), seed(inst.a, 1.0);
        break;
      }
      case AOp::Ddt:   // d/dt: the resistive tangent of the operand becomes reactive
        for (size_t w = 0; w < t.words; ++w)
          for (uint64_t bits = t.mask(ia)[w] & kResistive; bits != 0; bits &= bits - 1) {
            const size_t channel = w * 64 + static_cast<size_t>(std::countr_zero(bits));
            t.set(i, channel + 1, t.get(ia, channel));
          }
        break;
      case AOp::CallN: {   // a MathN function (sinh, atan2, ...): its slopes in Math-class ops
        Builtin b = static_cast<Builtin>(inst.a);
        if (!isPureMath(b)) break;
        uint32_t args[3], count = 0;
        for (uint32_t cell = inst.b; cell != kNone32 && cell < n && count < 3; cell = old.body.insts[cell].b) args[count++] = old.body.insts[cell].a;
        if (count == 0 || count > 2 || args[0] == kNone32 || (count > 1 && args[1] == kNone32)) break;
        const uint32_t first = args[0], second = count > 1 ? args[1] : n;
        Tangents rule{nb};
        for (size_t w = 0; w < t.words; ++w)
          for (uint64_t bits = t.mask(first)[w] | t.mask(second)[w]; bits != 0; bits &= bits - 1) {
            const size_t channel = w * 64 + static_cast<size_t>(std::countr_zero(bits));
            uint32_t tx = t.get(first, channel), ty = t.get(second, channel);
            uint32_t x = remap[first], y = remap[second];
            uint32_t result = kNone32;
            if (tx != kNone32)
              if (uint32_t slope = rule.mathNSlope(b, 0, x, y, id); slope != kNone32) result = rule.mul(tx, slope);
            if (ty != kNone32)
              if (uint32_t slope = rule.mathNSlope(b, 1, x, y, id); slope != kNone32) result = rule.add(result, rule.mul(ty, slope));
            t.set(i, channel, result);
          }
        break;
      }
      case AOp::ContribFlow:
      case AOp::ContribPotential:
        for (size_t w = 0; w < t.words; ++w)
          for (uint64_t bits = t.mask(ic)[w]; bits != 0; bits &= bits - 1) {
            const size_t channel = w * 64 + static_cast<size_t>(std::countr_zero(bits));
            nb.effect(channel & 1 ? AOp::JacReact : AOp::JacResist, id, nets[channel / 2], t.get(ic, channel), old.body.origin[i]);
          }
        break;
      default: break;
    }
  };
  // Every unknown adds a share of the body again: a guess, only used to size tables.
  rebuildInto(m, out, after, kNoReplacement, fp, n + n * std::min<size_t>(unknowns, 6) / 3);
}

}  // namespace vams
