// Integers of more than 64 bits in analog code (IEEE 1364-2005 5.4): the operations, on values that `O` computes. A number is its pieces
// of 32 bits, the lowest first, each in a 64-bit integer, the bits beyond its width 0; so a sum of two and a product fit. Constants
// (sema/const_eval.cpp) and generated code (lower/wide.cpp) are the same text: O::V is a number there, an instruction here.
//
// O has: number(uint64_t), known(V, uint64_t&), add sub mul band bor bxor shl shr udiv umod (of 64 bits; by 0: 0), eq, less (0 or 1; less
// of values below 2^63), choose(c, x, y); and for reals R: real(double), toReal(V), toPiece(R) (whole, below 2^32), radd rmul rdiv,
// rfloor, rless, rchoose.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace vams {

template <class O>
class WideOps {
 public:
  using V = typename O::V;
  using R = typename O::R;
  using Pieces = std::vector<V>;
  enum Shift : uint8_t { Left, Right, Arithmetic };
  static constexpr uint32_t count(uint32_t width) { return (width + 31) / 32; }

  explicit WideOps(O& ops) : o(ops) {}

  // A number of 64 bits as its `width` low ones.
  Pieces ofLong(V v, uint32_t width) { return cut({low(v), high(v)}, width); }
  // The low 64 bits.
  V toLong(const Pieces& p) { return p.size() < 2 ? p[0] : o.bor(p[0], o.shl(p[1], n(32))); }
  // The 64 bits from piece 2 * k on.
  V word(const Pieces& p, uint32_t k) {
    return 2 * k + 1 < p.size() ? o.bor(p[2 * k], o.shl(p[2 * k + 1], n(32))) : p[2 * k];
  }

  Pieces cut(Pieces p, uint32_t width) {
    p.resize(count(width), n(0));
    if (width % 32) p.back() = o.band(p.back(), n(ones(width % 32)));
    return p;
  }
  // `p` of `from` bits as one of `to` bits.
  Pieces resized(Pieces p, uint32_t from, bool isSigned, uint32_t to) {
    if (to > from && isSigned) {
      const V fill = o.mul(negative(p, from), n(ones(32)));
      if (from % 32) p.back() = o.bor(p.back(), o.band(fill, n(ones(32) & ~ones(from % 32))));
      p.resize(count(to), fill);
    }
    return cut(std::move(p), to);
  }
  V negative(const Pieces& p, uint32_t width) { return o.shr(p[(width - 1) / 32], n((width - 1) % 32)); }
  V isZero(const Pieces& p) {
    V any = p[0];
    for (size_t k = 1; k < p.size(); ++k) any = o.bor(any, p[k]);
    return o.eq(any, n(0));
  }

  Pieces inverted(const Pieces& a, uint32_t width) {
    Pieces out;
    for (V x : a) out.push_back(o.bxor(x, n(ones(32))));
    return cut(std::move(out), width);
  }
  Pieces add(const Pieces& a, const Pieces& b, uint32_t width) { return sum(a, b, n(0), width); }
  Pieces sub(const Pieces& a, const Pieces& b, uint32_t width) { return sum(a, inverted(b, width), n(1), width); }
  Pieces negated(const Pieces& a, uint32_t width) { return sub(Pieces(a.size(), n(0)), a, width); }
  template <class Op>
  Pieces each(const Pieces& a, const Pieces& b, Op&& op) {
    Pieces out;
    for (size_t k = 0; k < a.size(); ++k) out.push_back(op(a[k], b[k]));
    return out;
  }
  Pieces choose(V c, const Pieces& x, const Pieces& y) {
    return each(x, y, [&](V a, V b) { return o.choose(c, a, b); });
  }
  Pieces mul(const Pieces& a, const Pieces& b, uint32_t width) {
    Pieces out(a.size(), n(0));
    for (size_t i = 0; i < a.size(); ++i) {
      if (isKnown(a[i], 0)) continue;
      V carry = n(0);
      for (size_t j = 0; i + j < a.size(); ++j) {  // at most (2^32 - 1)^2 + 2 (2^32 - 1) = 2^64 - 1
        const V t = o.add(o.add(o.mul(a[i], b[j]), out[i + j]), carry);
        out[i + j] = low(t), carry = high(t);
      }
    }
    return cut(std::move(out), width);
  }

  V equal(const Pieces& a, const Pieces& b) {
    V same = o.eq(a[0], b[0]);
    for (size_t k = 1; k < a.size(); ++k) same = o.band(same, o.eq(a[k], b[k]));
    return same;
  }
  V less(Pieces a, Pieces b, uint32_t width, bool isSigned) {
    if (isSigned)
      for (Pieces* p : {&a, &b}) p->back() = o.bxor(p->back(), n(uint64_t(1) << (width - 1) % 32));
    V below = o.less(a[0], b[0]);
    for (size_t k = 1; k < a.size(); ++k) below = o.bor(o.less(a[k], b[k]), o.band(o.eq(a[k], b[k]), below));
    return below;
  }

  // The count is unsigned.
  Pieces shifted(const Pieces& a, const Pieces& by, uint32_t width, Shift kind) {
    const V fill = kind == Arithmetic ? o.mul(negative(a, width), n(ones(32))) : n(0);
    Pieces x = kind == Arithmetic ? resized(a, width, true, 32 * count(width)) : a;
    uint64_t fixed = 0, piece0 = 0;  // a count that is known: at once
    bool isFixed = o.known(by[0], piece0);
    fixed = std::min<uint64_t>(piece0, width);
    for (size_t k = 1; k < by.size() && isFixed; ++k)
      if (uint64_t more = 0; !(isFixed = o.known(by[k], more)) || more != 0) fixed = width;
    if (isFixed)
      return cut(fixed < width ? moved(x, static_cast<uint32_t>(fixed), kind == Left, fill) : Pieces(x.size(), fill),
                 width);
    V beyond = n(0);  // a bit of the count that shifts everything out
    for (uint32_t bit = 0; bit < 32 * by.size(); ++bit) {
      const V piece = by[bit / 32];
      if (bit >= 32 || uint64_t(1) << bit >= width) {
        beyond = o.bor(beyond, o.shr(piece, n(bit % 32)));
        bit |= 31;
        continue;
      }
      const V on = o.band(o.shr(piece, n(bit)), n(1));
      if (!isKnown(on, 0)) x = choose(on, moved(x, uint32_t(1) << bit, kind == Left, fill), x);
    }
    return cut(choose(o.eq(beyond, n(0)), x, Pieces(x.size(), fill)), width);
  }

  // The quotient and the remainder of unsigned numbers; by 0: 0, as for shorter ones.
  std::pair<Pieces, Pieces> divided(const Pieces& a, const Pieces& b, uint32_t width) {
    const size_t size = a.size();
    Pieces q(size, n(0)), rest(size, n(0));
    if (std::all_of(b.begin() + 1, b.end(), [&](V x) { return isKnown(x, 0); })) {
      V r = n(0);
      for (size_t k = size; k-- > 0;) {
        const V part = o.bor(o.shl(r, n(32)), a[k]);
        q[k] = o.udiv(part, b[0]), r = o.umod(part, b[0]);
      }
      rest[0] = r;
      return {q, rest};
    }
    rest.push_back(n(0));
    Pieces less = b;  // -b, but for the 1
    less.push_back(n(0));
    for (V& x : less) x = o.bxor(x, n(ones(32)));
    for (uint32_t bit = width; bit-- > 0;) {
      V in = o.band(o.shr(a[bit / 32], n(bit % 32)), n(1));
      for (V& x : rest) {
        const V t = o.bor(o.shl(x, n(1)), in);
        x = low(t), in = high(t);
      }
      Pieces without;
      V carry = n(1);
      for (size_t k = 0; k <= size; ++k) {
        const V t = o.add(o.add(rest[k], less[k]), carry);
        without.push_back(low(t)), carry = high(t);
      }
      rest = choose(carry, without, rest);
      q[bit / 32] = o.bor(q[bit / 32], o.shl(carry, n(bit % 32)));
    }
    rest.pop_back();
    const V none = isZero(b);
    const Pieces zero(size, n(0));
    return {choose(none, zero, q), choose(none, zero, rest)};
  }
  std::pair<Pieces, Pieces> divided(const Pieces& a, const Pieces& b, uint32_t width, bool isSigned) {
    if (!isSigned) return divided(a, b, width);
    const V minusA = negative(a, width), minusB = negative(b, width);
    auto [q, r] = divided(choose(minusA, negated(a, width), a), choose(minusB, negated(b, width), b), width);
    return {choose(o.bxor(minusA, minusB), negated(q, width), q), choose(minusA, negated(r, width), r)};
  }

  // IEEE 1364-2005 Table 5-6; 0 ** -1, which is x there, is 0.
  Pieces power(const Pieces& a, uint32_t width, bool isSigned, const Pieces& e, uint32_t bits, bool signedExponent) {
    Pieces one(a.size(), n(0));
    one[0] = n(1);
    Pieces result = one, base = a;
    for (uint32_t bit = 0; bit < bits; ++bit) {
      bool more = false;
      for (uint32_t k = bit / 32; k < e.size(); ++k)
        more = more || !isKnown(k > bit / 32 ? e[k] : o.shr(e[k], n(bit % 32)), 0);
      if (!more) break;
      const V on = o.band(o.shr(e[bit / 32], n(bit % 32)), n(1));
      if (!isKnown(on, 0)) result = choose(on, mul(result, base, width), result);
      base = mul(base, base, width);
    }
    if (!signedExponent) return result;
    const Pieces minusOne = inverted(Pieces(a.size(), n(0)), width), zero(a.size(), n(0));
    Pieces inverse = choose(equal(a, one), one, zero);
    if (isSigned) inverse = choose(equal(a, minusOne), choose(o.band(e[0], n(1)), minusOne, one), inverse);
    return choose(negative(e, bits), inverse, result);
  }

  // The smallest k with 2^k >= the unsigned number: the bits of the number before it; 0 of 0.
  V clog2(const Pieces& p) {
    const uint32_t width = 32 * static_cast<uint32_t>(p.size());
    const V none = isZero(p);
    Pieces one(p.size(), n(0));
    one[0] = n(1);
    const Pieces before = sub(p, one, width);
    V bits = n(0);
    for (size_t k = 0; k < p.size(); ++k) {
      V x = before[k], here = n(0);
      for (uint32_t half : {16u, 8u, 4u, 2u, 1u}) {
        const V upper = o.shr(x, n(half)), has = o.eq(upper, n(0));
        here = o.choose(has, here, o.add(here, n(half)));
        x = o.choose(has, x, upper);
      }
      bits = o.choose(o.eq(before[k], n(0)), bits, o.add(o.add(here, x), n(32 * k)));
    }
    return o.choose(none, n(0), bits);
  }

  // The nearest real (the even one of two): once rounded.
  R toReal(const Pieces& p, uint32_t width, bool isSigned) {
    const V minus = isSigned ? negative(p, width) : n(0);
    Pieces a = isSigned ? choose(minus, negated(p, width), p) : p;
    while (a.size() < 3) a.push_back(n(0));
    // The highest piece that is not 0 and the two below it; of those below them only whether they are 0.
    V first = a[2], second = a[1], third = a[0], rest = n(0), below = n(0);
    R scale = o.real(1.0);
    for (size_t k = 3; k < a.size(); ++k) {
      below = o.bor(below, a[k - 3]);
      const V here = o.eq(a[k], n(0));
      first = o.choose(here, first, a[k]), second = o.choose(here, second, a[k - 1]);
      third = o.choose(here, third, a[k - 2]), rest = o.choose(here, rest, below);
      scale = o.rchoose(here, scale, o.real(std::ldexp(1.0, 32 * static_cast<int>(k - 2))));
    }
    // Two parts that are exact, of 52 and 45 bits.
    const V upper = o.bor(o.shl(first, n(20)), o.shr(second, n(12)));
    const V sticky = o.bxor(o.eq(rest, n(0)), n(1));
    const V lower = o.bor(o.bor(o.shl(o.band(second, n(0xfff)), n(33)), o.shl(third, n(1))), sticky);
    R r = o.radd(o.rmul(o.toReal(upper), o.real(0x1p44)), o.rmul(o.toReal(lower), o.real(0.5)));
    r = o.rmul(r, scale);
    return isSigned ? o.rchoose(minus, o.rmul(r, o.real(-1.0)), r) : r;
  }
  // The whole number nearest to `r` (of two the one away from 0), its low `width` bits; 0 of an infinity and of no number.
  Pieces fromReal(R r, uint32_t width) {
    const V minus = o.rless(r, o.real(0.0));
    r = o.rchoose(minus, o.rmul(r, o.real(-1.0)), r);
    r = o.rchoose(o.rless(r, o.real(HUGE_VAL)), r, o.real(0.0));
    const R whole = o.rfloor(r), part = o.radd(r, o.rmul(whole, o.real(-1.0)));
    r = o.rchoose(o.rless(part, o.real(0.5)), whole, o.radd(whole, o.real(1.0)));
    const uint32_t pieces = count(width);
    Pieces out(pieces, n(0));
    for (uint32_t k = std::min(pieces, 31u) + 1; k-- > 0;) {  // from the bits beyond the width down
      const R unit = o.real(std::ldexp(1.0, 32 * static_cast<int>(k)));
      const R digit = o.rfloor(o.rdiv(r, unit));
      if (k < pieces) out[k] = o.toPiece(digit);
      r = o.radd(r, o.rmul(o.rmul(digit, unit), o.real(-1.0)));
    }
    out = cut(std::move(out), width);
    return choose(minus, negated(out, width), out);
  }

 private:
  static constexpr uint64_t ones(uint32_t bits) { return (uint64_t(1) << bits) - 1; }
  V n(uint64_t v) { return o.number(v); }
  V low(V v) { return o.band(v, n(ones(32))); }
  V high(V v) { return o.shr(v, n(32)); }
  bool isKnown(V v, uint64_t what) {
    uint64_t is = 0;
    return o.known(v, is) && is == what;
  }
  Pieces sum(const Pieces& a, const Pieces& b, V carry, uint32_t width) {
    Pieces out;
    for (size_t k = 0; k < a.size(); ++k) {
      const V t = o.add(o.add(a[k], b[k]), carry);
      out.push_back(low(t)), carry = high(t);
    }
    return cut(std::move(out), width);
  }
  // By a fixed count below the width.
  Pieces moved(const Pieces& x, uint32_t by, bool left, V fill) {
    const uint32_t whole = by / 32, bits = by % 32;
    auto at = [&](size_t k) {
      return k < x.size() ? x[k] : left ? n(0) : fill;
    };  // (below 0: a huge k)
    Pieces out;
    for (size_t k = 0; k < x.size(); ++k) {
      const V from = left ? at(k - whole) : at(k + whole);
      if (bits == 0)
        out.push_back(from);
      else if (left)
        out.push_back(low(o.bor(o.shl(from, n(bits)), o.shr(at(k - whole - 1), n(32 - bits)))));
      else
        out.push_back(low(o.bor(o.shr(from, n(bits)), o.shl(at(k + whole + 1), n(32 - bits)))));
    }
    return out;
  }
  O& o;
};

// On numbers.
struct NumberOps {
  using V = uint64_t;
  using R = double;
  V number(uint64_t v) const { return v; }
  bool known(V v, uint64_t& is) const { return is = v, true; }
  V add(V x, V y) const { return x + y; }
  V sub(V x, V y) const { return x - y; }
  V mul(V x, V y) const { return x * y; }
  V band(V x, V y) const { return x & y; }
  V bor(V x, V y) const { return x | y; }
  V bxor(V x, V y) const { return x ^ y; }
  V shl(V x, V by) const { return by < 64 ? x << by : 0; }
  V shr(V x, V by) const { return by < 64 ? x >> by : 0; }
  V udiv(V x, V y) const { return y ? x / y : 0; }
  V umod(V x, V y) const { return y ? x % y : 0; }
  V eq(V x, V y) const { return x == y; }
  V less(V x, V y) const { return x < y; }
  V choose(V c, V x, V y) const { return c ? x : y; }
  R real(double r) const { return r; }
  R toReal(V v) const { return static_cast<double>(v); }
  V toPiece(R r) const { return static_cast<uint64_t>(r); }
  R radd(R x, R y) const { return x + y; }
  R rmul(R x, R y) const { return x * y; }
  R rdiv(R x, R y) const { return x / y; }
  R rfloor(R x) const { return std::floor(x); }
  V rless(R x, R y) const { return x < y; }
  R rchoose(V c, R x, R y) const { return c ? x : y; }
};

}  // namespace vams
