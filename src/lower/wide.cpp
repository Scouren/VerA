// Integers of more than 64 bits (sema/wide_expr.h): the operations as instructions on 64-bit integers.
#include "vams/sema/wide_expr.h"

#include "lowering.h"
#include "vams/base/int_semantics.h"

namespace vams {
namespace {

struct Instructions {
  using V = uint32_t;
  using R = uint32_t;
  Lowering& l;
  uint32_t origin;

  // Constants are folded here, not by a later pass: a fixed count or a known piece decides what is made at all.
  V op(AOp what, uint32_t x, uint32_t y, Type type = Type::Long) {
    double p = 0.0, q = 0.0;
    if (type == Type::Long && l.b.isConst(x, &p) && l.b.isConst(y, &q))
      return l.b.constant(evalArith(what, type, p, q), type);
    return l.b.value(what, type, x, y, kNone32, origin);
  }
  V number(uint64_t v) { return l.b.constant(longSlot(static_cast<int64_t>(v)), Type::Long); }
  bool known(V v, uint64_t& is) {
    double slot = 0.0;
    if (!l.b.isConst(v, &slot)) return false;
    return is = static_cast<uint64_t>(longOf(slot)), true;
  }
  V add(V x, V y) { return op(AOp::Add, x, y); }
  V sub(V x, V y) { return op(AOp::Sub, x, y); }
  V mul(V x, V y) { return op(AOp::Mul, x, y); }
  // Pieces that are 0 are many (a word shifted to its place): they make no instruction.
  bool isZero(V v) {
    uint64_t is = 1;
    return known(v, is) && is == 0;
  }
  V band(V x, V y) { return isZero(x) ? x : isZero(y) ? y : op(AOp::BitAnd, x, y); }
  V bor(V x, V y) { return isZero(x) ? y : isZero(y) ? x : op(AOp::BitOr, x, y); }
  V bxor(V x, V y) { return isZero(x) ? y : isZero(y) ? x : op(AOp::BitXor, x, y); }
  V shl(V x, V by) { return isZero(x) || isZero(by) ? x : op(AOp::Shl, x, by); }
  V shr(V x, V by) { return isZero(x) || isZero(by) ? x : op(AOp::LShr, x, by); }
  V udiv(V x, V y) { return op(AOp::UDiv, x, y); }
  V umod(V x, V y) { return op(AOp::UMod, x, y); }
  V eq(V x, V y) { return op(AOp::CmpEq, x, y); }
  V less(V x, V y) { return op(AOp::CmpLt, x, y); }
  V pick(V c, uint32_t x, uint32_t y, Type type) {
    if (uint64_t is = 0; known(c, is)) return is ? x : y;
    const uint32_t truth = l.b.value(AOp::Cvt, Type::Integer, c, kNone32, kNone32, origin);
    return l.b.value(AOp::Select, type, truth, x, y, origin);
  }
  V choose(V c, V x, V y) { return x == y ? x : pick(c, x, y, Type::Long); }

  R real(double r) { return l.b.constant(r, Type::Real); }
  R toReal(V v) { return l.b.value(AOp::Cvt, Type::Real, v, kNone32, kNone32, origin); }
  V toPiece(R r) { return l.b.value(AOp::Cvt, Type::Long, r, kNone32, kNone32, origin); }
  R radd(R x, R y) { return op(AOp::Add, x, y, Type::Real); }
  R rmul(R x, R y) { return op(AOp::Mul, x, y, Type::Real); }
  R rdiv(R x, R y) { return op(AOp::Div, x, y, Type::Real); }
  R rfloor(R x) { return l.b.value(AOp::Call, Type::Real, static_cast<uint32_t>(Builtin::Floor), x, kNone32, origin); }
  V rless(R x, R y) {
    const uint32_t truth = op(AOp::CmpLt, x, y, Type::Integer);
    return l.b.value(AOp::Cvt, Type::Long, truth, kNone32, kNone32, origin);
  }
  R rchoose(V c, R x, R y) { return pick(c, x, y, Type::Real); }

  V leaf(HExprId e) {
    if (l.h.op(e) == HOp::Const && l.h.isWide(e))
      return number(static_cast<uint64_t>(l.pool.value(InternId(l.h.a(e))).i));
    const uint32_t v = l.expr(e);
    if (l.h.type(e) == Type::Long) return v;
    double slot = 0.0;
    if (l.b.isConst(v, &slot)) return number(static_cast<uint64_t>(static_cast<int64_t>(slot)));
    return l.b.value(AOp::Cvt, Type::Long, v, kNone32, kNone32, origin);
  }
  R realLeaf(HExprId e) { return l.expr(e); }
  void divisor(HExprId, const std::vector<V>&) {}  // (by 0 it is 0)
  bool affords(HExprId e, uint64_t operations) {
    if (operations <= uint64_t(1) << 24) return true;
    l.unimplemented(l.h.nodeOf(e), "an operation on so many bits that it takes more than 16,777,216 instructions");
    return false;
  }
  // Of an expression that several statements in a row take a part of each (HModule::partsTaken): made by the first of them.
  template <class Make>
  std::vector<V> whole(HExprId e, Make&& make) {
    const auto taken = l.h.partsTaken.find(e.v);
    if (taken == l.h.partsTaken.end()) return make();
    auto it = l.parts.find(e.v);
    if (it == l.parts.end()) it = l.parts.emplace(e.v, std::pair(make(), taken->second)).first;
    std::vector<V> have = it->second.first;
    if (--it->second.second == 0) l.parts.erase(it);
    return have;
  }
  template <class Then, class Else>
  std::vector<V> select(HExprId cond, Then&& thenArm, Else&& elseArm) {
    std::vector<V> x, y;
    l.exprDiamond(l.expr(cond), origin, [&] { return x = thenArm(), 0u; }, [&] { return y = elseArm(), 0u; });
    for (size_t k = 0; k < x.size(); ++k) x[k] = l.b.value(AOp::Phi, Type::Long, x[k], y[k], kNone32, origin);
    return x;
  }
};

using Wide = WideExpr<Instructions>;

}  // namespace

// A value that is no more than 64 bits itself: what is asked of a wider operand, or the low 64 bits of `e`. kNone32: no such operand.
uint32_t Lowering::ofWide(HExprId e) {
  const HOp op = h.op(e);
  const uint32_t origin = h.nodeOf(e).v;
  Instructions o{*this, origin};
  Wide wide{h, o};
  if (h.isWide(e)) return wide.w.toLong(wide(e));
  if (op == HOp::Call) {
    if (static_cast<Builtin>(h.a(e)) != Builtin::Clog2 || !h.isWide(HExprId(h.extra[h.b(e) + 1]))) return kNone32;
    const uint32_t bits = wide.w.clog2(wide(HExprId(h.extra[h.b(e) + 1])));
    return b.value(AOp::Cvt, Type::Integer, bits, kNone32, kNone32, origin);
  }
  const HExprId a(h.a(e));
  if (isComparison(op) && h.isWide(a)) return wide.compared(e);
  if (op == HOp::Cvt && h.type(e) == Type::Real && h.isWide(a)) return wide.real(a);
  return kNone32;
}

// The value as words of 64 bits, the lowest first.
std::vector<uint32_t> Lowering::words(HExprId e) {
  Instructions o{*this, h.nodeOf(e).v};
  Wide wide{h, o};
  const std::vector<uint32_t> p = wide(e);
  std::vector<uint32_t> out;
  for (uint32_t k = 0; 2 * k < p.size(); ++k) out.push_back(wide.w.word(p, k));
  return out;
}

}  // namespace vams
