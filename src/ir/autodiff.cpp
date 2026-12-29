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
// creates carries ir::kTangent (ir_core.h).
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
#include <optional>
#include <vector>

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
  uint32_t tv(AOp op, uint32_t a, uint32_t b = kNone32, uint32_t c = kNone32) {
    return nb.value(op, Type::Real, a, b, c, 0, ir::kTangent);
  }
  uint32_t test(AOp op, uint32_t a, uint32_t b) { return nb.value(op, Type::Integer, a, b, kNone32, 0, ir::kTangent); }
  uint32_t call(Builtin b, uint32_t x) {
    return nb.value(AOp::Call, Type::Real, static_cast<uint32_t>(b), x, kNone32, 0, ir::kTangent);
  }

  uint32_t zero() const { return kNone32; }  // "no dependence": nothing is emitted for it
  uint32_t orZero(uint32_t t) const { return t == kNone32 ? nb.zero() : t; }
  uint32_t add(uint32_t x, uint32_t y) { return x == kNone32 ? y : y == kNone32 ? x : tv(AOp::Add, x, y); }
  uint32_t sub(uint32_t x, uint32_t y) {
    return y == kNone32 ? x : x == kNone32 ? tv(AOp::Neg, y) : tv(AOp::Sub, x, y);
  }
  uint32_t mul(uint32_t t, uint32_t factor) { return t == kNone32 ? kNone32 : tv(AOp::Mul, t, factor); }

  // `slope` if it is finite, else 0: an infinite or NaN slope never reaches the Jacobian.
  uint32_t finiteOrZero(uint32_t slope, uint32_t alsoRequire = kNone32) {
    uint32_t magnitude = call(Builtin::Abs, slope);
    uint32_t infinity = nb.constant(std::numeric_limits<double>::infinity());
    uint32_t finite = test(AOp::CmpLt, magnitude, infinity);  // false for NaN as well
    uint32_t usable = alsoRequire == kNone32 ? finite : test(AOp::LogAnd, alsoRequire, finite);
    return tv(AOp::Select, usable, slope, nb.zero());
  }

  // d pow(x, y) / dx with v = pow(x, y) already computed: y * v / x, so that a power
  // costs one call to pow, not two. At x == 0 that quotient is 0 / 0; the slope there is
  // y * pow(0, y - 1): 1 for y == 1, 0 for y > 1, and not finite (so: 0) for y < 1.
  uint32_t powSlopeBase(uint32_t x, uint32_t y, uint32_t v) {
    double exponent = 0;
    if (nb.isConst(y, &exponent) && exponent == 2.0) return tv(AOp::Mul, y, x);  // y * pow(x, 1), exactly
    uint32_t scaled = tv(AOp::Mul, y, v);
    uint32_t quotient = tv(AOp::Div, scaled, x);
    uint32_t awayFromZero = finiteOrZero(quotient);
    uint32_t one = nb.constant(1.0);
    uint32_t linear = test(AOp::CmpEq, y, one);
    uint32_t atZero = tv(AOp::Select, linear, one, nb.zero());
    return tv(AOp::Select, x, awayFromZero, atZero);  // a select tests its condition against zero: `x != 0`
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
      case Builtin::Sqrt: {  // 0.5 / v is infinite at v == 0 and NaN below it: the slope is 0 unless v > 0
        uint32_t half = nb.constant(0.5);
        uint32_t steep = tv(AOp::Div, half, v);
        uint32_t positive = test(AOp::CmpGt, v, nb.zero());
        return tv(AOp::Select, positive, steep, nb.zero());
      }
      case Builtin::Abs: {
        uint32_t positive = test(AOp::CmpGt, x, nb.zero());  // abs(x) = x > 0 ? x : -x: the -x arm at zero
        uint32_t minusOne = nb.constant(-1.0), one = nb.constant(1.0);
        return tv(AOp::Select, positive, one, minusOne);
      }
      case Builtin::Pow: return arg == 0 ? powSlopeBase(x, y, v) : powSlopeExponent(x, v);
      case Builtin::Min:
      case Builtin::Max: {  // 1 for the operand the value came from, 0 for the other
        // (builtinTangent selects between the two tangents with this comparison instead of multiplying)
        uint32_t firstWins = test(b == Builtin::Min ? AOp::CmpLt : AOp::CmpGt, x, y);
        return arg == 0 ? firstWins
                        : nb.value(AOp::LogNot, Type::Integer, firstWins, kNone32, kNone32, 0, ir::kTangent);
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
    auto sq = [&](uint32_t a) {
      return tv(AOp::Mul, a, a);
    };
    auto inv = [&](uint32_t a) {
      return tv(AOp::Div, one, a);
    };
    auto half = [&](uint32_t a) {
      return tv(AOp::Mul, nb.constant(0.5), a);
    };
    switch (b) {
      case Builtin::Sinh:
        return half(tv(AOp::Add, call(Builtin::Exp, x), call(Builtin::Exp, tv(AOp::Neg, x))));  // cosh
      case Builtin::Cosh:
        return half(tv(AOp::Sub, call(Builtin::Exp, x), call(Builtin::Exp, tv(AOp::Neg, x))));  // sinh
      case Builtin::Asin: return finiteOrZero(inv(call(Builtin::Sqrt, tv(AOp::Sub, one, sq(x)))));
      case Builtin::Acos: return finiteOrZero(tv(AOp::Neg, inv(call(Builtin::Sqrt, tv(AOp::Sub, one, sq(x))))));
      case Builtin::
          Asinh: {  // 1 / sqrt(x^2 + 1); for |x| > 1 as (1/|x|) / sqrt(1 + 1/x^2), whose square does not overflow
        uint32_t magnitude = call(Builtin::Abs, x);
        uint32_t large = test(AOp::CmpGt, magnitude, one);
        uint32_t reciprocal = inv(magnitude);
        uint32_t t = tv(AOp::Select, large, reciprocal, magnitude);
        uint32_t square = sq(t);
        uint32_t root = call(Builtin::Sqrt, tv(AOp::Add, square, one));
        uint32_t top = tv(AOp::Select, large, t, one);
        return tv(AOp::Div, top, root);
      }
      case Builtin::Acosh: {  // the two roots apart: no overflow of x * x
        uint32_t below = call(Builtin::Sqrt, tv(AOp::Sub, x, one));
        uint32_t above = call(Builtin::Sqrt, tv(AOp::Add, x, one));
        return finiteOrZero(inv(tv(AOp::Mul, below, above)));
      }
      case Builtin::Atanh: return finiteOrZero(inv(tv(AOp::Sub, one, sq(x))));
      case Builtin::Ln1p: return finiteOrZero(inv(tv(AOp::Add, one, x)));
      case Builtin::Expm1: return call(Builtin::Exp, x);
      case Builtin::Atan2: {  // atan2(y = x, x = y): d/dfirst = second / r2, d/dsecond = -first / r2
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
    if (b == Builtin::Min || b == Builtin::Max) {  // the conditional form: value and tangent come from the same operand
      uint32_t firstWins = once(0, [&] { return builtinDerivative(b, 0, x, y, v); });
      uint32_t first = orZero(tx), second = orZero(ty);
      return tv(AOp::Select, firstWins, first, second);
    }
    uint32_t left = kNone32, right = kNone32;
    if (tx != kNone32) {
      uint32_t slope = once(0, [&] { return builtinDerivative(b, 0, x, y, v); });
      left = mul(tx, slope);
    }
    if (ty != kNone32) {  // for pow: only an exponent that moves with the solve pays for the ln
      uint32_t slope = once(1, [&] { return builtinDerivative(b, 1, x, y, v); });
      right = mul(ty, slope);
    }
    return add(left, right);
  }

  // The same of a MathN function (sinh, atan2, ...): its slopes in Math-class ops.
  uint32_t mathNTangent(Builtin b, uint32_t x, uint32_t y, uint32_t v, uint32_t tx, uint32_t ty) {
    uint32_t result = kNone32;
    if (tx != kNone32)
      if (uint32_t slope = mathNSlope(b, 0, x, y, v); slope != kNone32) result = mul(tx, slope);
    if (ty != kNone32)
      if (uint32_t slope = mathNSlope(b, 1, x, y, v); slope != kNone32) result = add(result, mul(ty, slope));
    return result;
  }

  // Tangent of the instruction `inst` (new id `v`, operands already remapped to A/B/C),
  // given the tangents ta/tb/tc of its operands. EXTEND(amir-op): derivative rule of a new op.
  uint32_t of(const ir::Inst& inst, uint32_t v, uint32_t A, uint32_t B, uint32_t C, uint32_t ta, uint32_t tb,
              uint32_t tc) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Phi: {
        if (ta == kNone32 && tb == kNone32) return kNone32;
        uint32_t first = orZero(ta), second = orZero(tb);
        return tv(AOp::Phi, first, second);
      }
      case AOp::Neg: return ta == kNone32 ? kNone32 : tv(AOp::Neg, ta);
      case AOp::IntToReal: return ta;
      case AOp::Mod: {  // fmod(A, B) = A - B * trunc(A / B), and trunc is piecewise constant
        if (tb == kNone32) return ta;
        uint32_t whole = once(0, [&] {
          return nb.value(AOp::Div, Type::Integer, A, B, kNone32, 0, ir::kTangent);
        });  // an Integer division truncates
        uint32_t scaled = mul(tb, whole);
        return sub(ta, scaled);
      }
      case AOp::Add: return add(ta, tb);
      case AOp::Sub: return sub(ta, tb);
      case AOp::Mul: {
        uint32_t left = mul(ta, B), right = mul(tb, A);
        return add(left, right);
      }
      case AOp::Div: {                                   // v = A / B  =>  dv = (dA - dB * v) * (1 / B)
        if (inst.type == Type::Integer) return kNone32;  // truncated: piecewise constant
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
      case AOp::Select: {  // operands: condition A, then B, else C
        if (tb == kNone32 && tc == kNone32) return kNone32;
        uint32_t first = orZero(tb), second = orZero(tc);
        return tv(AOp::Select, A, first, second);
      }
      case AOp::Call:  // operands: built-in A, first argument B, second argument C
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
      case AOp::Shl:  // Type::Long: integers, no tangent
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod:
      case AOp::Cvt:  // an integer on one side
      case AOp::Same:
      case AOp::Turn:       // made behind this pass
      case AOp::Bitcast:    // the bits of a real are no differentiable function of it
      case AOp::Potential:  // handled by the caller (it is where tangents start)
      case AOp::Ddt:        // handled by the caller (moves a tangent between channels)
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
      case AOp::ParamIn:  // set-up code (AmirModule::setup): no unknowns there
      case AOp::ParamSet:
      case AOp::ParamCheck:
      case AOp::Count_:
      case AOp::None_: return kNone32;
    }
    std::unreachable();
  }
};

// Per op: which slots hold a value a tangent can come from (V or O operands), and
// whether the instruction is differentiated by Tangents::of.
enum : uint8_t { kValueA = 1, kValueB = 2, kValueC = 4, kByRule = 8 };
constexpr auto kDiff = [] {
  std::array<uint8_t, idx(AOp::Count_)> t{};
  auto value = [](ir::Operand k) {
    return k == ir::Operand::V || k == ir::Operand::O;
  };
  for (size_t i = 0; i < t.size(); ++i) {
    const ir::OpInfo& oi = kAmirOps[i];
    bool rule = (oi.flags & ir::Pure) != 0 && i != idx(AOp::Potential) && i != idx(AOp::Ddt);
    t[i] = static_cast<uint8_t>((value(oi.a) ? kValueA : 0) | (value(oi.b) ? kValueB : 0) |
                                (value(oi.c) ? kValueC : 0) | (rule ? kByRule : 0));
  }
  return t;
}();

// The tangents of every instruction: channel 2 * u is the resistive tangent for unknown u,
// channel 2 * u + 1 the reactive one. Most values depend on few unknowns or none, and in a
// flattened design of ten thousand unknowns still on two or three, so a row holds only the
// channels in which its instruction depends on something: segments of 64 channels, each a
// mask and the place of its ids, one per set bit in rising order. Time and memory are those
// of the tangents that exist, whatever the size of the system.
struct TangentTable {
  struct Segment {
    uint64_t bits;
    uint32_t word;   // channels [64 * word, 64 * word + 64)
    uint32_t first;  // the id of its lowest set bit: ids[first]
  };
  struct Row {
    uint32_t begin, end;  // of segments
  };
  ArenaVec<Segment> segments;
  ArenaVec<uint32_t> ids;
  Row* rows;

  TangentTable(Arena& arena, uint32_t insts) : segments(arena), ids(arena), rows(arena.array<Row>(size_t(insts) + 1)) {
    std::memset(rows, 0, (size_t(insts) + 1) * sizeof(Row));  // the last row: a slot without a value
  }
  bool empty(uint32_t inst) const { return rows[inst].begin == rows[inst].end; }

  // fn(channel, id) for every tangent of `inst`, in rising order of the channel.
  template <class Fn>
  void each(uint32_t inst, Fn&& fn) const {
    for (uint32_t s = rows[inst].begin; s < rows[inst].end; ++s) {
      const Segment seg = segments[s];
      uint32_t at = seg.first;
      for (uint64_t bits = seg.bits; bits != 0; bits &= bits - 1)
        fn(seg.word * 64 + static_cast<uint32_t>(std::countr_zero(bits)), ids[at++]);
    }
  }

  // Makes the row of `inst`: for every channel in which one of the operand rows x, y, z has
  // a tangent, in rising order, fn(channel, tangent of x, of y, of z), kNone32 where there
  // is none; the result is the row's tangent there (kNone32: none).
  template <class Fn>
  void combine(uint32_t inst, uint32_t x, uint32_t y, uint32_t z, Fn&& fn) {
    Row in[3] = {rows[x], rows[y], rows[z]};
    const uint32_t begin = segments.size();
    for (;;) {
      Segment cur[3];  // the operands' segments at the lowest word that is left
      uint32_t word = kNone32;
      for (const Row& r : in)
        if (r.begin < r.end) word = std::min(word, segments[r.begin].word);
      if (word == kNone32) break;
      for (int k = 0; k < 3; ++k)
        if (in[k].begin < in[k].end && segments[in[k].begin].word == word)
          cur[k] = segments[in[k].begin++];
        else
          cur[k] = Segment{0, word, 0};
      Segment made{0, word, ids.size()};
      for (uint64_t bits = cur[0].bits | cur[1].bits | cur[2].bits; bits != 0; bits &= bits - 1) {
        const int bit = std::countr_zero(bits);
        uint32_t t[3];
        for (int k = 0; k < 3; ++k) t[k] = cur[k].bits >> bit & 1 ? ids[cur[k].first++] : kNone32;
        const uint32_t id = fn(word * 64 + static_cast<uint32_t>(bit), t[0], t[1], t[2]);
        if (id == kNone32) continue;
        ids.push_back(id);
        made.bits |= uint64_t(1) << bit;
      }
      if (made.bits != 0) segments.push_back(made);
    }
    rows[inst] = Row{begin, segments.size()};
  }
  void set(uint32_t inst, uint32_t channel, uint32_t id) {  // appends to the last row made: channels in rising order
    if (empty(inst)) rows[inst] = Row{segments.size(), segments.size()};
    if (empty(inst) || segments.back().word != channel / 64) {
      segments.push_back(Segment{0, channel / 64, ids.size()});
      ++rows[inst].end;
    }
    segments.back().bits |= uint64_t(1) << (channel % 64);
    ids.push_back(id);
  }
};

// The one or two arguments of a MathN function: instructions, `n` for none.
std::optional<std::pair<uint32_t, uint32_t>> mathNArguments(const AmirModule& m, const ir::Inst& in) {
  if (static_cast<AOp>(in.op) != AOp::CallN || !isPureMath(static_cast<Builtin>(in.a))) return std::nullopt;
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  uint32_t args[3] = {n, n, n}, count = 0;
  for (uint32_t cell = in.b; cell < n && count < 3; cell = m.body.insts[cell].b) {
    args[count] = std::min(m.body.insts[cell].a, n);
    if (args[count++] == n) return std::nullopt;  // an omitted one
  }
  if (count == 0 || count > 2) return std::nullopt;
  return std::pair(args[0], args[1]);
}

// The body again, with the tangents of every value, and what each contribution adds to the Jacobian.
class Differentiator {
 public:
  Differentiator(const AmirModule& module, Arena& arena)
      : m(module), n(static_cast<uint32_t>(module.body.insts.size())), t(arena, n) {
    findUnknowns(arena);
  }
  void into(AmirModule& out, FpModel fp) {
    auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t id, const uint32_t* remap) {
      if (unknowns != 0) follow(nb, i, id, remap);
    };
    // Every unknown adds a share of the body again: a guess, only used to size tables.
    rebuildInto(m, out, after, kNoReplacement, fp, n + n * std::min<size_t>(unknowns, 6) / 3);
  }

 private:
  // Every net some `potential` reads, in the order of the nets.
  void findUnknowns(Arena& arena) {
    const uint32_t numNets = static_cast<uint32_t>(m.nets.size());
    uint8_t* reads = arena.array<uint8_t>(numNets + 1);  // [numNets]: ground
    std::memset(reads, 0, numNets + 1);
    nets = arena.array<uint32_t>(numNets);
    unknownOf = arena.array<uint32_t>(numNets + 1);
    for (const ir::Inst& inst : m.body.insts)
      if (static_cast<AOp>(inst.op) == AOp::Potential)
        reads[std::min(inst.a, numNets)] = reads[std::min(inst.b, numNets)] = 1;
    for (uint32_t net = 0; net < numNets; ++net) {
      nets[unknowns] = net;
      unknownOf[net] = unknowns;
      unknowns += reads[net];
    }
  }

  // The tangents of instruction i, which has become `id`.
  void follow(AmirBuilder& nb, uint32_t i, uint32_t id, const uint32_t* remap) {
    const ir::Inst& inst = m.body.insts[i];
    if (kDiff[inst.op] & kByRule) return byRule(nb, i, id, remap);
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Potential: {  // d V(p, n) / d V(p) = 1, / d V(n) = -1, in the order of the unknowns
        if (inst.a == inst.b) break;
        auto seed = [&](uint32_t net, double sign) {
          if (net != kNone32) t.set(i, 2 * unknownOf[net], nb.constant(sign));
        };
        if (inst.a < inst.b)
          seed(inst.a, 1.0), seed(inst.b, -1.0);
        else
          seed(inst.b, -1.0), seed(inst.a, 1.0);
        break;
      }
      case AOp::Ddt:  // d/dt: the resistive tangent (an even channel) of the operand becomes reactive
        t.each(std::min(inst.a, n), [&](uint32_t channel, uint32_t tangent) {
          if (channel % 2 == 0) t.set(i, channel + 1, tangent);
        });
        break;
      case AOp::CallN:
        if (const auto args = mathNArguments(m, inst)) {
          Tangents rule{nb};
          const auto [x, y] = *args;
          t.combine(i, x, y, n, [&](uint32_t, uint32_t tx, uint32_t ty, uint32_t) {
            return rule.mathNTangent(static_cast<Builtin>(inst.a), remap[x], remap[y], id, tx, ty);
          });
        }
        break;
      case AOp::ContribFlow:
      case AOp::ContribPotential:
        t.each(std::min(inst.c, n), [&](uint32_t channel, uint32_t tangent) {
          nb.effect(channel & 1 ? AOp::JacReact : AOp::JacResist, id, nets[channel / 2], tangent, m.body.origin[i]);
        });
        break;
      default: break;
    }
  }
  // The tangent follows the value: where the simplifier replaced the instruction by a
  // constant or by one of its operands (x * 1, pow(x, 1), a select on a constant), the
  // derivative is none, or that operand's. Together with "a tangent that is the
  // constant 0 is no dependence" below, this keeps structural zeros structural without
  // ever folding `t * 0`.
  void byRule(AmirBuilder& nb, uint32_t i, uint32_t id, const uint32_t* remap) {
    const ir::Inst& inst = m.body.insts[i];
    const uint32_t kind = kDiff[inst.op];
    const uint32_t ia = kind & kValueA ? std::min(inst.a, n) : n, ib = kind & kValueB ? std::min(inst.b, n) : n,
                   ic = kind & kValueC ? std::min(inst.c, n) : n;
    if ((t.empty(ia) && t.empty(ib) && t.empty(ic)) || nb.isConst(id)) return;
    const uint32_t A = remap[ia], B = remap[ib], C = remap[ic];
    if (const uint32_t follows = id == A ? ia : id == B ? ib : id == C ? ic : kNone32; follows != kNone32) {
      t.rows[i] = t.rows[follows];
      return;
    }
    Tangents rule{nb};
    t.combine(i, ia, ib, ic, [&](uint32_t, uint32_t ta, uint32_t tb, uint32_t tc) {
      const uint32_t result = rule.of(inst, id, A, B, C, ta, tb, tc);
      double constant = 1.0;
      return nb.isConst(result, &constant) && constant == 0.0 ? kNone32 : result;  // identically zero
    });
  }

  const AmirModule& m;
  const uint32_t n;
  TangentTable t;
  uint32_t unknowns = 0;
  uint32_t *nets = nullptr, *unknownOf = nullptr;  // per unknown, per net
};
}  // namespace

void differentiate(const AmirModule& m, AmirModule& out, FpModel fp) {
  static thread_local Arena arena;
  arena.reset();
  Differentiator(m, arena).into(out, fp);
}

namespace {

bool isDdx(const ir::Inst& in) {
  return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx;
}

// A call whose result only observers see (an output variable nothing reads back, a system task: the gm and
// Cgg of a compact model's operating point) needs no derivative of its own. It stays a call as well, and takes
// the tangent the Jacobian has made anyway, where the expansion is a second forward-mode chain through the
// whole model for every unknown asked for (a third of BSIM-CMG's arithmetic).
void keepObservedDdx(AmirModule& m) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  if (std::ranges::none_of(m.body.insts, isDdx)) return;
  std::vector<uint8_t> steers(n, 0),
      read(m.memory.size(), 0);  // values, and variables, something else than an observer uses
  std::vector<std::vector<uint32_t>> stored(m.memory.size());
  std::vector<uint32_t> work;
  auto mark = [&](uint32_t v) {
    if (v < n && !steers[v]) steers[v] = 1, work.push_back(v);
  };
  auto operands = [&](const ir::Inst& in) {
    const uint32_t traits = kAmirTraits[in.op];
    if (traits & ir::kRefA) mark(in.a);
    if (traits & ir::kRefB) mark(in.b);
    if (traits & ir::kRefC) mark(in.c);
  };
  for (const ir::Inst& in : m.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::SysTask) continue;
    if (op == AOp::Store && in.a < stored.size())
      stored[in.a].push_back(in.c), mark(in.b);
    else if (kAmirTraits[in.op] & ir::kRoot)
      operands(in);
  }
  while (!work.empty()) {
    const ir::Inst& in = m.body.insts[work.back()];
    work.pop_back();
    operands(in);
    if (static_cast<AOp>(in.op) != AOp::Load || in.a >= read.size() || read[in.a]) continue;
    read[in.a] = 1;  // so does what is stored there, in this evaluation or an earlier one
    for (uint32_t v : stored[in.a]) mark(v);
  }
  for (uint32_t i = 0; i < n; ++i)
    if (ir::Inst& in = m.body.insts[i]; !steers[i] && isDdx(in)) in.flags |= ir::kDdxKept;
}

// One round of expandDdx: the calls of ddx that depend on their unknown by operations with a rule only become the tangents
// of their operand.
class DdxRound {
 public:
  explicit DdxRound(AmirModule& module) : m(module), n(static_cast<uint32_t>(module.body.insts.size())) {}

  // False: nothing is left to expand.
  bool run() {
    std::vector<uint32_t> calls;
    for (uint32_t i = 0; i < n; ++i)
      if (isDdx(m.body.insts[i]) && !(m.body.insts[i].flags & ir::kDdxKept)) calls.push_back(i);
    if (calls.empty()) return false;
    for (uint32_t c : calls)
      if (const uint32_t u = unknownOf(c); u != kNone32 && !std::ranges::contains(unknowns, u)) unknowns.push_back(u);
    nU = static_cast<uint32_t>(unknowns.size());
    findDependences();
    if (std::ranges::none_of(calls, [&](uint32_t c) { return expands(c); })) {
      for (uint32_t c : calls) m.body.insts[c].flags |= ir::kDdxKept;  // what is left keeps its call
      return false;
    }
    tan.assign((size_t(n) + 1) * nU, kNone32);
    auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t id, const uint32_t* remap) {
      if (!opaque[i]) follow(nb, i, id, remap);
    };
    auto replace = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, uint32_t, uint32_t) -> uint32_t {
      const ir::Inst& in = m.body.insts[i];
      if (!isDdx(in) || (in.flags & ir::kDdxKept) || !expands(i)) return kNone32;
      const auto u = std::ranges::find(unknowns, unknownOf(i)) - unknowns.begin();
      const uint32_t t = row(operand(i, 0))[u];
      return t == kNone32 ? nb.zero() : t;
    };
    rebuildAmir(m, after, replace, FpModel::Exact, 2 * size_t(n));
    return true;
  }

 private:
  uint32_t operand(uint32_t call, int k) const {
    uint32_t cell = m.body.insts[call].b;
    for (; k > 0 && cell < n; --k) cell = m.body.insts[cell].b;
    return cell < n ? m.body.insts[cell].a : kNone32;
  }
  // The unknown a call names, or kNone32: it is not constant.
  uint32_t unknownOf(uint32_t call) const {
    const uint32_t at = operand(call, 1);
    if (at >= n || static_cast<AOp>(m.body.insts[at].op) != AOp::Const) return kNone32;
    return static_cast<uint32_t>(m.consts[m.body.insts[at].a]);
  }
  bool expands(uint32_t call) const {
    const uint32_t value = operand(call, 0);
    return value < n && unknownOf(call) != kNone32 && !opaque[value];
  }

  // Per instruction, which of the unknowns it depends on, and whether through an operation without a rule.
  void findDependences() {
    std::vector<uint8_t> stored(m.memory.size(), 0);
    for (const ir::Inst& in : m.body.insts)
      if (static_cast<AOp>(in.op) == AOp::Store && in.a < stored.size()) stored[in.a] = 1;
    opaque.assign(size_t(n) + 1, 0);
    depends.assign((size_t(n) + 1) * nU, 0);
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = m.body.insts[i];
      uint8_t* dep = depends.data() + size_t(i) * nU;
      if (static_cast<AOp>(in.op) == AOp::Potential) {
        for (uint32_t u = 0; u < nU; ++u) dep[u] = (in.a == unknowns[u]) != (in.b == unknowns[u]);
        continue;
      }
      if (static_cast<AOp>(in.op) == AOp::FlowUnknown) {
        for (uint32_t u = 0; u < nU; ++u) dep[u] = m.nets.size() + in.a == unknowns[u];
        continue;
      }
      auto take = [&](uint32_t from) {
        if (from >= n) return;
        opaque[i] |= opaque[from];
        for (uint32_t u = 0; u < nU; ++u) dep[u] |= depends[size_t(from) * nU + u];
      };
      if (kDiff[in.op] & kValueA) take(in.a);
      if (kDiff[in.op] & kValueB) take(in.b);
      if (kDiff[in.op] & kValueC) take(in.c);
      if (hides(i, stored)) opaque[i] = 1;
    }
  }
  // Whether instruction i has no rule for a dependence that it has, or may have.
  bool hides(uint32_t i, const std::vector<uint8_t>& stored) const {
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::Phi && (in.a >= i || in.b >= i)) return true;  // (no loop is lowered to one)
    if ((kDiff[in.op] & kByRule) || op == AOp::Arg) return false;
    if (op == AOp::CallN && isPureMath(static_cast<Builtin>(in.a))) return false;
    if (op == AOp::Load) return in.type == Type::Real && in.a < stored.size() && stored[in.a];
    if (op == AOp::FlowProbe || op == AOp::FlowProbeKeyed) return true;
    // ddt, an operator with state, a call of ddx not expanded yet
    const auto dep = depends.begin() + static_cast<ptrdiff_t>(size_t(i) * nU);
    return in.type == Type::Real && std::any_of(dep, dep + nU, [](uint8_t d) { return d != 0; });
  }

  uint32_t* row(uint32_t i) { return tan.data() + size_t(std::min(i, n)) * nU; }
  // The tangents of instruction i, which has become `id`.
  void follow(AmirBuilder& nb, uint32_t i, uint32_t id, const uint32_t* remap) {
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    uint32_t* mine = row(i);
    if (op == AOp::Potential || op == AOp::FlowUnknown) {
      for (uint32_t u = 0; u < nU; ++u)
        if (depends[size_t(i) * nU + u])
          mine[u] = nb.constant(op == AOp::Potential && in.b == unknowns[u] ? -1.0 : 1.0);
      return;
    }
    const uint32_t kind = kDiff[in.op];
    Tangents rule{nb};
    if (kind & kByRule) {
      if (nb.isConst(id)) return;
      const uint32_t ia = kind & kValueA ? std::min(in.a, n) : n, ib = kind & kValueB ? std::min(in.b, n) : n,
                     ic = kind & kValueC ? std::min(in.c, n) : n;
      for (uint32_t u = 0; u < nU; ++u) {
        const uint32_t ta = row(ia)[u], tb = row(ib)[u], tc = row(ic)[u];
        if (ta != kNone32 || tb != kNone32 || tc != kNone32)
          mine[u] = rule.of(in, id, remap[ia], remap[ib], remap[ic], ta, tb, tc);
      }
    } else if (const auto args = mathNArguments(m, in)) {
      const auto [x, y] = *args;
      for (uint32_t u = 0; u < nU; ++u)
        mine[u] = rule.mathNTangent(static_cast<Builtin>(in.a), remap[x], remap[y], id, row(x)[u], row(y)[u]);
    }
  }

  AmirModule& m;
  const uint32_t n;
  std::vector<uint32_t> unknowns;  // those asked for
  uint32_t nU = 0;
  std::vector<uint8_t> opaque, depends;  // depends: [instruction][unknown], as tan
  std::vector<uint32_t> tan;
};

}  // namespace

// ddx(f, x) (LRM 4.5.6) as instructions: the tangent of f along x, by the rules above, so
// that the derivative is a value like any other, with derivatives of its own (a conductance
// `ddx(q, V(a))` in a contribution, a second derivative). Innermost calls first. Where f reaches
// x through something without a rule here (a variable kept in memory, an analog operator with
// state), the call stays: its value is then the evaluation's own tangent, and its derivative is
// not tracked.
void expandDdx(AmirModule& m) {
  constexpr int kDeepest = 64;  // calls of ddx inside each other
  keepObservedDdx(m);
  for (int round = 0; round < kDeepest; ++round)
    if (!DdxRound(m).run()) return;
}

}  // namespace vams
