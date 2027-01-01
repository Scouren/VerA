// The width and the signedness of integer expressions (IEEE 1364-2005 5.4, 5.5; LRM 3.2, 4.2).
//
// An integer expression has a shape: its width in bits | kSignedShape. Up to 32 bits its type is Integer (the
// value held as 32 two's complement bits, extended from the width by the signedness), beyond that Type::Long
// (the same with 64 bits). One of more than 64 bits is a Long, too, whose operations are those of its whole width where it is
// evaluated (HModule::isWide, sema/wide_expr.h).
//
// An operation is first computed at the shape of its own operands (`integerExpr`). Inside a wider or unsigned
// expression, or assigned to an integer variable, it is made again from its operands in that context (5.4.1,
// 5.5.2; `inContext`). Two rules of the analog language differ from 1364:
//   - in arithmetic the result of a comparison or a logical operation is an integer value, 0 or 1 (LRM 4.2.1,
//     4.2.5): `-5 * (a > b)` is -5 or 0. (Compared itself, in a concatenation and in a display field it is one
//     unsigned bit: docs/analog.md.) A discrete value read in an analog block is an integer too (LRM 7.3.1);
//   - a 32-bit operation is that of `integer` operands (LRM 3.2): beyond 32 bits its value is extended (LRM
//     4.2.9), the operation is not widened.
#include "analyzer.h"

#include "vams/base/int_semantics.h"

namespace vams::sema {

// An integer variable or parameter that is no array: what a bit or part select names.
bool Analyzer::integralObject(const Entity& e) const {
  if (e.kind == Entity::Var)
    return !m_.vars[e.index].isArray && (m_.vars[e.index].type == Type::Integer || m_.vars[e.index].type == Type::Long);
  return e.kind == Entity::Param && !m_.params[e.index].isArray() &&
         (m_.params[e.index].type == Type::Integer || m_.params[e.index].type == Type::Long ||
          m_.params[e.index].words != 0);
}

// The shape of `e` on its own.
uint32_t Analyzer::shapeOf(HExprId e) const {
  if (m_.type(e) == Type::Integer && !has(e, kSized) && !isKnownBits(e)) return isTruth(e) ? 1 : kIntegerShape;
  return m_.shapeOf(e);
}

HExprId Analyzer::withShape(HExprId e, uint32_t shape) {
  m_.exprShape[e.v] = shape;
  m_.anyWide |= widthOf(shape) > 64;
  facts_[e.v] |= kSized | kNumber;
  return e;
}

// The constant `v` (extended as its shape says) of up to 32 bits.
HExprId Analyzer::sizedInt(uint32_t v, uint32_t shape, NodeId n) {
  return shape == kIntegerShape ? intImm(static_cast<int32_t>(v), n) : sizedLiteral(v, shape, n);
}

// The same as an operand that was written with a size: its own shape even if that is an `integer`'s (a concatenation takes it).
HExprId Analyzer::sizedLiteral(uint32_t v, uint32_t shape, NodeId n) {
  const HExprId e =
      add(HOp::IntImm, Type::Integer, v, widthOf(shape) | (isSignedShape(shape) ? HModule::kSignedImm : 0), n);
  if (shape != kIntegerShape) facts_[e.v] |= kSized;
  return e;
}

HExprId Analyzer::paramRef(uint32_t index, NodeId n) {
  const HParam& p = m_.params[index];
  if (const uint32_t words = p.words, shape = p.longShape; words != 0) {
    ScratchVec<Bits> parts;
    for (uint32_t k = (widthOf(shape) + 31) / 32; k-- > 0;)
      parts.push_back({paramRef(words + k, n), std::min(widthOf(shape) - 32 * k, 32u)});
    const HExprId bits = joined(parts, widthOf(shape), n);
    return isSignedShape(shape) ? widened(bits, shape) : bits;
  }
  const HExprId e = add(HOp::ParamRef, p.type, index, 0, n);
  if (p.longShape == 0 || p.longShape == kIntegerShape) return e;
  facts_[e.v] |= kSized;
  return p.ranged && !p.local ? sizedResult(e, p.longShape, true) : e;  // (a card may give more bits)
}

HExprId Analyzer::longConst(int64_t v, uint32_t shape, NodeId n) {
  m_.anyWide |= widthOf(shape) > 64;
  return add(HOp::Const, Type::Long, c_.pool.getLong(v).v, shape, n);
}

// The constant with these bits, 32 in a piece, the lowest first; 0 beyond them.
HExprId Analyzer::bitsConst(std::span<const uint32_t> bits, uint32_t shape, NodeId n) {
  const uint32_t width = widthOf(shape);
  auto word = [&](uint32_t k) {
    const uint64_t low = 2 * k < bits.size() ? bits[2 * k] : 0, high = 2 * k + 1 < bits.size() ? bits[2 * k + 1] : 0;
    return high << 32 | low;
  };
  if (width <= 64) {
    const uint64_t top = uint64_t(1) << (width - 1), v = isSignedShape(shape) ? (word(0) ^ top) - top : word(0);
    return width <= 32 ? sizedLiteral(static_cast<uint32_t>(v), shape, n)
                       : longConst(static_cast<int64_t>(v), shape, n);
  }
  ScratchVec<Bits> parts;
  for (uint32_t k = (width + 63) / 64; k-- > 0;)
    if (!parts.empty() || word(k) != 0 || k == 0)
      parts.push_back({longConst(static_cast<int64_t>(word(k)), 64, n), std::min(width - 64 * k, 64u)});
  if (parts.size() == 1 && (word(0) >> 63) == 0) return longConst(static_cast<int64_t>(word(0)), shape, n);
  uint32_t total = 0;
  for (const Bits& b : parts) total += b.width;
  return widened(joined(parts, total, n), shape);
}

// The integer `e` with the bits of `shape`: more than it has, extended as its own shape says, or fewer.
HExprId Analyzer::widened(HExprId e, uint32_t shape) {
  m_.anyWide |= widthOf(shape) > 64;
  return norm(longValue(e), shape);
}

// A Long expression of constants only (no parameter: a card may change those) becomes its value;
// so does its conversion.
HExprId Analyzer::fold(HExprId e) {
  if (isError(e) || usesParam(e) || !isConstant(e) || m_.isWide(e)) return e;
  auto r = evalConst(m_, e, paramValues_, c_.pool, c_.strings);
  if (!r) return e;
  if (m_.type(e) == Type::Long) return add(HOp::Const, Type::Long, c_.pool.getLong(r->i).v, shapeOf(e), m_.nodeOf(e));
  if (m_.type(e) == Type::Integer && m_.op(e) == HOp::Cvt) return intImm(static_cast<int32_t>(r->i), m_.nodeOf(e));
  if (m_.type(e) == Type::Real && r->type == Type::Real) return realImm(r->r, m_.nodeOf(e));
  return e;
}

// `e` as a Long: the value as it is held, where an unsigned number of 32 bits may be negative ...
HExprId Analyzer::heldBits(HExprId e) {
  return m_.type(e) == Type::Long ? e : fold(add(HOp::Cvt, Type::Long, e.v, 0, m_.nodeOf(e)));
}

// ... the number it stands for ...
HExprId Analyzer::longValue(HExprId e) {
  if (m_.type(e) == Type::Long || isSignedShape(operandShape(e)) || notNegative(e)) return heldBits(e);
  return norm(heldBits(e), 32);
}

// ... and its bits read as an unsigned number.
HExprId Analyzer::unsignedBits(HExprId e) {
  const uint32_t width = widthOf(shapeOf(e));
  const HExprId x = heldBits(e);
  return width >= 64 || notNegative(e) ? x : norm(x, width);
}

// Known not to be negative as an int32 (only what is cheap to see).
bool Analyzer::notNegative(HExprId e) const {
  if (m_.type(e) != Type::Integer) return false;
  if (isTruth(e)) return true;
  if (auto it = m_.exprShape.find(e.v);
      it != m_.exprShape.end() && !isSignedShape(it->second) && widthOf(it->second) < 32)
    return true;
  if (m_.op(e) == HOp::IntImm) return static_cast<int32_t>(m_.a(e)) >= 0;
  if (m_.op(e) == HOp::Const) return c_.pool.value(InternId(m_.a(e))).i >= 0;
  return m_.op(e) == HOp::BitAnd && (notNegative(HExprId(m_.b(e))) || notNegative(HExprId(m_.a(e))));
}

// An unsized constant (and an operation on some): its value is the same in every context.
bool Analyzer::isUnsized(HExprId e) const {
  switch (m_.op(e)) {
    case HOp::Const: return m_.type(e) == Type::Integer;
    case HOp::Neg:
    case HOp::BitNot: return isUnsized(HExprId(m_.a(e)));
    case HOp::Add:
    case HOp::Sub:
    case HOp::Mul: return isUnsized(HExprId(m_.b(e))) && isUnsized(HExprId(m_.a(e)));
    default: return false;
  }
}

Analyzer::IntegerOperation Analyzer::operationOf(HExprId e) const {
  if (auto it = operations_.find(e.v); it != operations_.end()) return it->second;
  if (m_.type(e) != Type::Integer || isTruth(e) || m_.exprShape.contains(e.v)) return {};
  const HExprId a(m_.a(e)), b(m_.b(e));
  switch (m_.op(e)) {
    case HOp::Neg: return {TK::Minus, a, HExprId()};
    case HOp::BitNot: return {TK::Tilde, a, HExprId()};
    case HOp::Add: return {TK::Plus, a, b};
    case HOp::Sub: return {TK::Minus, a, b};
    case HOp::Mul: return {TK::Star, a, b};
    case HOp::Div: return {TK::Slash, a, b};
    case HOp::Mod: return {TK::Percent, a, b};
    case HOp::BitAnd: return {TK::Amp, a, b};
    case HOp::BitOr: return {TK::Pipe, a, b};
    case HOp::BitXor: return {TK::Caret, a, b};
    case HOp::Select: return {TK::Question, HExprId(m_.extra[m_.b(e)]), HExprId(m_.extra[m_.b(e) + 1]), a};
    default: return {};
  }
}

// Whether the low bits of `e` are others in an unsigned context: a signed quotient, remainder or
// `>>>` in it, or an operand narrower than the context (sign-extended there, zero-extended here).
bool Analyzer::dependsOnSign(HExprId e, uint32_t width) const {
  const uint32_t shape = operandShape(e);
  if (!isSignedShape(shape)) return false;
  const IntegerOperation o = operationOf(e);
  if (o.op == TK::Eof) return widthOf(shape) < width;
  if (o.op == TK::Slash || o.op == TK::Percent || o.op == TK::AShr) return true;
  const bool own = o.op == TK::Shl || o.op == TK::Shr || o.op == TK::StarStar;  // b is an operand on its own
  return (o.b.valid() && !own && dependsOnSign(o.b, width)) || dependsOnSign(o.a, width);
}

// `e` as an operand of an expression of the shape `to` (at least as wide as `e`): an Integer for
// up to 32 bits, else a Long.
HExprId Analyzer::inContext(HExprId e, uint32_t to) {
  if (isError(e)) return e;
  const uint32_t from = operandShape(e), width = widthOf(from);
  if (from == to) return e;
  const bool wider = width < widthOf(to) && width != 32;
  if (wider || (width == widthOf(to) && dependsOnSign(e, width)))
    if (const IntegerOperation o = operationOf(e); o.op != TK::Eof) return operation(o, to, m_.nodeOf(e));
  const bool zeroExtended = isSignedShape(from) && !isSignedShape(to);
  if (widthOf(to) > 64) return widened(zeroExtended && !isUnsized(e) ? norm(longValue(e), width) : e, to);
  if (widthOf(to) <= 32) {
    if (!zeroExtended || width == 32) return e;
    return sizedResult(add(HOp::BitAnd, Type::Integer, e.v,
                           intImm(static_cast<int32_t>(lowMask(width)), m_.nodeOf(e)).v, m_.nodeOf(e)),
                       to, false);
  }
  const HExprId x = longValue(e);
  return zeroExtended && width < 64 && !isUnsized(e) ? norm(x, width) : x;
}

// The result of an operation at its shape: the bits beyond the width cut off if it may have some.
HExprId Analyzer::sizedResult(HExprId x, uint32_t shape, bool mayOverflow) {
  const NodeId n = m_.nodeOf(x);
  const uint32_t width = widthOf(shape);
  if (width > 64) return withShape(x, shape);
  if (width > 32) return norm(x, shape);
  if (mayOverflow && width < 32) {
    x = add(HOp::BitAnd, Type::Integer, x.v, intImm(static_cast<int32_t>(lowMask(width)), n).v, n);
    if (isSignedShape(shape)) {  // (x ^ top) - top: the top bit extended
      const HExprId top = intImm(int32_t(1) << (width - 1), n);
      x = add(HOp::Sub, Type::Integer, add(HOp::BitXor, Type::Integer, x.v, top.v, n).v, top.v, n);
    }
  }
  if (shape == kIntegerShape) return x;
  if (!usesParam(x))
    if (auto v = quietConst(x)) return sizedInt(static_cast<uint32_t>(v->i), shape, n);
  return withShape(x, shape);
}

// The operation `o` at the shape of its context.
HExprId Analyzer::operation(const IntegerOperation& o, uint32_t shape, NodeId n) {
  const bool isLong = widthOf(shape) > 32, isSigned = isSignedShape(shape);
  const Type type = isLong ? Type::Long : Type::Integer;
  const HExprId a = inContext(o.a, shape);
  if (o.op == TK::Shl || o.op == TK::Shr || o.op == TK::AShl || o.op == TK::AShr)
    return shifted(o.op, a, o.b, shape, n);
  if (o.op == TK::StarStar) return power(a, o.b, shape, n);
  if (!o.b.valid()) return sizedResult(add(o.op == TK::Minus ? HOp::Neg : HOp::BitNot, type, a.v, 0, n), shape, true);
  const HExprId b = inContext(o.b, shape);
  auto result = [&](HOp op, bool mayOverflow) {
    return sizedResult(add(op, type, a.v, b.v, n), shape, mayOverflow);
  };
  switch (o.op) {
    case TK::Question: return sizedResult(select(o.cond, a, b, type, n), shape, false);
    case TK::Plus: return result(HOp::Add, true);
    case TK::Minus: return result(HOp::Sub, true);
    case TK::Star: return result(HOp::Mul, true);
    case TK::Amp: return result(HOp::BitAnd, false);
    case TK::Pipe: return result(HOp::BitOr, false);
    case TK::Caret: return result(HOp::BitXor, false);
    case TK::TildeCaret:
    case TK::CaretTilde:
      return sizedResult(add(HOp::BitNot, type, add(HOp::BitXor, type, a.v, b.v, n).v, 0, n), shape, true);
    case TK::Slash:
    case TK::Percent: {
      const HOp op = o.op == TK::Slash ? HOp::Div : HOp::Mod;
      if (isLong && !isSigned && widthOf(shape) >= 64) return result(op == HOp::Div ? HOp::UDiv : HOp::UMod, false);
      if (isLong || isSigned || widthOf(shape) < 32 || (notNegative(a) && notNegative(b))) return result(op, isSigned);
      const HExprId q = longOp(op, unsignedBits(a), unsignedBits(b), n);  // unsigned numbers of 32 bits (1364 5.1.5)
      return sizedResult(add(HOp::Cvt, Type::Integer, q.v, 0, n), shape, false);
    }
    default: return errorExpr(n);
  }
}

// `a` shifted by `count`, an unsigned number on its own (1364 5.1.12); `>>` shifts zeros in.
HExprId Analyzer::shifted(TK tok, HExprId a, HExprId count, uint32_t shape, NodeId n) {
  const bool left = tok == TK::Shl || tok == TK::AShl, arithmetic = tok == TK::AShr && isSignedShape(shape);
  const uint32_t width = widthOf(shape);
  if (width <= 64 && widthOf(shapeOf(count)) > 64) {  // with as many bits as only such a count is good for
    const HExprId x = widened(left || arithmetic ? a : norm(heldBits(a), width), 65 | (shape & kSignedShape));
    const HExprId low = norm(shifted(tok, x, count, 65 | (shape & kSignedShape), n), shape);
    return width > 32 ? low : sizedResult(fold(add(HOp::Cvt, Type::Integer, low.v, 0, n)), shape, true);
  }
  const HExprId by = widthOf(shapeOf(count)) == 32
                         ? heldBits(count)
                         : unsignedBits(count);  // (of 32 bits, a negative one is as good as a huge one)
  if (width > 64)
    return withShape(add(left ? HOp::Shl : arithmetic ? HOp::AShr : HOp::Shr, Type::Long, a.v, by.v, n), shape);
  HExprId x = heldBits(a);
  if (!left && !arithmetic && width < 64 && !notNegative(a)) x = norm(x, width);
  x = longOp(left ? HOp::Shl : arithmetic ? HOp::AShr : HOp::Shr, x, by, n);
  if (width > 32) return norm(x, shape);
  return sizedResult(fold(add(HOp::Cvt, Type::Integer, x.v, 0, n)), shape, true);
}

HExprId Analyzer::power(HExprId a, HExprId exponent, uint32_t shape, NodeId n) {
  if (widthOf(shape) <= 64 && widthOf(operandShape(exponent)) > 64) {
    const uint32_t wide = 65 | (shape & kSignedShape);
    const HExprId low = norm(power(widened(a, wide), exponent, wide, n), shape);
    return widthOf(shape) > 32 ? low : sizedResult(fold(add(HOp::Cvt, Type::Integer, low.v, 0, n)), shape, true);
  }
  if (widthOf(shape) > 64) return withShape(add(HOp::Pow, Type::Long, a.v, longValue(exponent).v, n), shape);
  if (widthOf(shape) > 32) return sizedResult(longOp(HOp::Pow, a, longValue(exponent), n), shape, true);
  if (m_.type(exponent) == Type::Integer && (isSignedShape(operandShape(exponent)) || notNegative(exponent)))
    return sizedResult(add(HOp::Pow, Type::Integer, a.v, exponent.v, n), shape, true);
  return sizedResult(add(HOp::Cvt, Type::Integer, longOp(HOp::Pow, longValue(a), longValue(exponent), n).v, 0, n),
                     shape, true);
}

// The operation `o` on its own: at the common shape of its operands (Table 5-22).
HExprId Analyzer::integerExpr(const IntegerOperation& o, NodeId n) {
  if (isError(o.a) || (o.b.valid() && isError(o.b))) return errorExpr(n);
  const bool ofLeft = !o.b.valid() || o.op == TK::Shl || o.op == TK::Shr || o.op == TK::AShl || o.op == TK::AShr ||
                      o.op == TK::StarStar;
  const uint32_t shape = ofLeft ? operandShape(o.a) : commonShape(operandShape(o.a), operandShape(o.b));
  const HExprId e = operation(o, shape, n);
  operations_.emplace(e.v, o);
  return e;
}

// A comparison of two integers: at their common shape, unsigned unless both are signed (LRM 4.2.9).
// The result of another comparison is one unsigned bit here (1364 5.5.1).
HExprId Analyzer::compared(HOp op, HExprId l, HExprId r, NodeId n) {
  if (!isSized(l) && !isSized(r) && !isTruth(l) && !isTruth(r)) return add(op, Type::Integer, l.v, r.v, n);
  auto own = [&](HExprId e) {
    return isKnownBits(e) ? kIntegerShape : shapeOf(e);
  };
  const uint32_t shape = commonShape(own(l), own(r));
  HExprId x = inContext(l, shape), y = inContext(r, shape);
  const bool byOrder =
      !isSignedShape(shape) && op != HOp::CmpEq && op != HOp::CmpNe;  // unsigned: the sign bits flipped
  if (widthOf(shape) <= 32) {
    if (byOrder && widthOf(shape) == 32 && !(notNegative(x) && notNegative(y))) {
      const HExprId flip = intImm(INT32_MIN, n);
      x = add(HOp::BitXor, Type::Integer, x.v, flip.v, n);
      y = add(HOp::BitXor, Type::Integer, y.v, flip.v, n);
    }
    return add(op, Type::Integer, x.v, y.v, n);
  }
  if (byOrder && widthOf(shape) == 64) {
    const HExprId flip = longConst(INT64_MIN, kLongShape, n);
    x = longOp(HOp::BitXor, x, flip, n);
    y = longOp(HOp::BitXor, y, flip, n);
  }
  return add(HOp::Cvt, Type::Integer, add(op, Type::Long, x.v, y.v, n).v, 0, n);
}

// `x != 0` of an integer, as an operand of a logical operation or a condition.
HExprId Analyzer::truthOf(HExprId e) {
  if (m_.type(e) != Type::Long) return e;
  const NodeId n = m_.nodeOf(e);
  const uint32_t shape = m_.isWide(e) ? shapeOf(e) : kLongShape;
  return add(HOp::Cvt, Type::Integer, add(HOp::CmpNe, Type::Long, e.v, longConst(0, shape, n).v, n).v, 0, n);
}

// An integer expression as a real: the number it stands for, rounded once.
HExprId Analyzer::integerToReal(HExprId e) {
  const NodeId n = m_.nodeOf(e);
  if (m_.type(e) == Type::Integer) {
    if (isSignedShape(operandShape(e)) || notNegative(e)) return add(HOp::IntToReal, Type::Real, e.v, 0, n);
    return fold(add(HOp::Cvt, Type::Real, longValue(e).v, 0, n));
  }
  const HExprId r = fold(add(HOp::Cvt, Type::Real, e.v, 0, n));
  const uint32_t shape = shapeOf(e);
  if (isSignedShape(shape) || widthOf(shape) != 64) return r;
  // Unsigned, its top bit set: twice its half, the bit shifted out kept in the lowest one.
  const HExprId one = longConst(1, kLongShape, n);
  const HExprId negative =
      fold(add(HOp::Cvt, Type::Integer, add(HOp::CmpLt, Type::Long, e.v, longConst(0, kLongShape, n).v, n).v, 0, n));
  const HExprId half = longOp(HOp::BitOr, longOp(HOp::Shr, e, one, n), longOp(HOp::BitAnd, e, one, n), n);
  return fold(select(negative,
                     add(HOp::Mul, Type::Real, fold(add(HOp::Cvt, Type::Real, half.v, 0, n)).v, realImm(2.0, n).v, n),
                     r, Type::Real, n));
}

// The integer `e` assigned to an `integer`: a context of 32 bits (1364 5.4.1), the low 32 bits kept.
HExprId Analyzer::assignedInteger(HExprId e) {
  if (m_.type(e) == Type::Long) return fold(add(HOp::Cvt, Type::Integer, e.v, 0, m_.nodeOf(e)));
  return isSized(e) ? inContext(e, 32 | (operandShape(e) & kSignedShape)) : e;
}

// `width` bits of `value` from bit `low` on, unsigned; bits it does not have are 0.
HExprId Analyzer::selectBits(NodeId n, HExprId value, HExprId low, uint32_t width) {
  if (isError(value) || isError(low)) return errorExpr(n);
  const HExprId bits = shifted(TK::Shr, value, low, operandShape(value) & ~kSignedShape, n);
  if (width > 32) return widened(bits, width);
  const HExprId x = toInt(bits);
  return width >= 32
             ? x
             : sizedResult(add(HOp::BitAnd, Type::Integer, x.v, intImm(static_cast<int32_t>(lowMask(width)), n).v, n),
                           width, false);
}

}  // namespace vams::sema
