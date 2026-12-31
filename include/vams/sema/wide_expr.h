// An integer expression of more than 64 bits (HModule::isWide) as its pieces (base/wide_ops.h): for the constant evaluator and the lowering.
#pragma once
#include <bit>

#include "vams/base/wide_ops.h"
#include "vams/sema/hir.h"

namespace vams {

// O, besides what WideOps asks for: leaf(e), an expression of at most 64 bits as a 64-bit integer; realLeaf(e);
// divisor(e, pieces), the divisor of `e`; affords(e, n), whether it may take so many operations (it says so if not); whole(e, make), make() or what it gave before; and select(cond, x, y), the pieces of the arm that `cond` takes, only that arm evaluated (x and y give them).
template <class O>
struct WideExpr {
  const HModule& h;
  O& o;
  WideOps<O> w{o};
  using Pieces = typename WideOps<O>::Pieces;

  uint32_t widthOf(HExprId e) const { return HModule::widthOf(h.shapeOf(e)); }
  bool isSigned(HExprId e) const { return (h.shapeOf(e) & HModule::kSignedShape) != 0; }

  Pieces operator()(HExprId e) {
    return o.whole(e, [&] { return computed(e); });
  }
  Pieces computed(HExprId e) {
    const uint32_t width = widthOf(e);
    const HExprId a(h.a(e)), b(h.b(e));
    if (!h.isWide(e)) return w.ofLong(o.leaf(e), width);
    switch (const HOp op = h.op(e)) {
      case HOp::Const: return w.resized(w.ofLong(o.leaf(e), 64), 64, isSigned(e), width);
      case HOp::LongNorm: return w.resized((*this)(a), widthOf(a), isSigned(a), width);
      case HOp::Cvt: return w.fromReal(o.realLeaf(a), width);
      case HOp::Neg: return w.negated((*this)(a), width);
      case HOp::BitNot: return w.inverted((*this)(a), width);
      case HOp::Select:
        return o.select(
            a, [&] { return (*this)(HExprId(h.extra[h.b(e)])); },
            [&] { return (*this)(HExprId(h.extra[h.b(e) + 1])); });
      default: {
        const Pieces x = (*this)(a), y = (*this)(b), zero(x.size(), o.number(0));
        const uint64_t size = x.size();
        auto each = [&](auto f) {
          return w.each(x, y, f);
        };
        using V = typename O::V;
        switch (op) {
          case HOp::Add: return w.add(x, y, width);
          case HOp::Sub: return w.sub(x, y, width);
          case HOp::Mul: return o.affords(e, 3 * size * size) ? w.mul(x, y, width) : zero;
          case HOp::BitAnd: return each([&](V p, V q) { return o.band(p, q); });
          case HOp::BitOr: return each([&](V p, V q) { return o.bor(p, q); });
          case HOp::BitXor: return each([&](V p, V q) { return o.bxor(p, q); });
          case HOp::Shl: return w.shifted(x, y, width, w.Left);
          case HOp::Shr: return w.shifted(x, y, width, w.Right);
          case HOp::AShr: return w.shifted(x, y, width, w.Arithmetic);
          case HOp::Pow:
            if (!o.affords(e, 6 * size * size * significant(y))) return zero;
            return w.power(x, width, isSigned(e), y, widthOf(b), isSigned(b));
          case HOp::Div:
          case HOp::UDiv:
          case HOp::Mod:
          case HOp::UMod: {
            o.divisor(e, y);
            if (!o.affords(e, significant(y) <= 32 ? size : 8 * size * width)) return zero;
            auto [quotient, rest] = w.divided(x, y, width, isSigned(e));
            return op == HOp::Div || op == HOp::UDiv ? quotient : rest;
          }
          default: std::unreachable();
        }
      }
    }
  }
  // How many of the low bits may be 1.
  uint64_t significant(const Pieces& p) {
    for (size_t k = p.size(); k-- > 0;) {
      uint64_t v = 0;
      if (!o.known(p[k], v)) return 32 * (k + 1);
      if (v != 0) return 32 * k + static_cast<uint64_t>(std::bit_width(v));
    }
    return 0;
  }
  // A comparison of two of one shape: 0 or 1.
  typename O::V compared(HExprId e) {
    const Pieces x = (*this)(HExprId(h.a(e))), y = (*this)(HExprId(h.b(e)));
    const uint32_t width = widthOf(HExprId(h.a(e)));
    const bool sign = isSigned(HExprId(h.a(e)));
    auto denied = [&](typename O::V v) {
      return o.bxor(v, o.number(1));
    };
    switch (h.op(e)) {
      case HOp::CmpEq: return w.equal(x, y);
      case HOp::CmpNe: return denied(w.equal(x, y));
      case HOp::CmpLt: return w.less(x, y, width, sign);
      case HOp::CmpGe: return denied(w.less(x, y, width, sign));
      case HOp::CmpGt: return w.less(y, x, width, sign);
      default: return denied(w.less(y, x, width, sign));
    }
  }
  typename O::R real(HExprId e) { return w.toReal((*this)(e), widthOf(e), isSigned(e)); }
};

inline bool isComparison(HOp op) {
  return op >= HOp::CmpLt && op <= HOp::CmpNe;
}

}  // namespace vams
