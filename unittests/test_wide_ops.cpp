// The integers of more than 64 bits of analog code (vams/base/wide_ops.h) against __int128, and beyond its width against each other.
#include <random>

#include "ut.h"
#include "vams/base/wide_ops.h"

using namespace vams;

namespace {

__extension__ typedef unsigned __int128 U128;
__extension__ typedef __int128 I128;
using Ops = WideOps<NumberOps>;
using Pieces = Ops::Pieces;

struct Random {
  std::mt19937_64 r{20261231};
  // Numbers with runs of zeros and ones: the carries and the edges are there.
  U128 bits(uint32_t width) {
    U128 v = 0;
    for (int k = 0; k < 4; ++k) {
      const uint64_t kind = r() % 4, piece = kind == 0 ? 0 : kind == 1 ? 0xffffffff : r() & 0xffffffff;
      v = v << 32 | piece;
    }
    if (r() % 4 == 0) v >>= r() % 128;
    return width < 128 ? v & ((U128(1) << width) - 1) : v;
  }
};
Pieces pieces(U128 v, uint32_t width) {
  Pieces p;
  for (uint32_t k = 0; k < Ops::count(width); ++k) p.push_back(static_cast<uint32_t>(k < 4 ? v >> (32 * k) : 0));
  return p;
}
U128 number(const Pieces& p) {
  U128 v = 0;
  for (size_t k = p.size(); k-- > 0;) v = v << 32 | p[k];
  return v;
}
U128 low(U128 v, uint32_t width) {
  return width < 128 ? v & ((U128(1) << width) - 1) : v;
}
I128 extended(U128 v, uint32_t width) {
  return width < 128 ? static_cast<I128>(v << (128 - width)) >> (128 - width) : static_cast<I128>(v);
}

}  // namespace

TEST(wide_operations_are_those_of_the_compilers_128_bits) {
  NumberOps o;
  Ops w(o);
  Random random;
  int wrong = 0;
  auto same = [&](const Pieces& got, U128 want, uint32_t width) {
    wrong += number(got) != low(want, width);
  };
  for (int turn = 0; turn < 20000; ++turn) {
    const uint32_t width = 65 + static_cast<uint32_t>(random.r() % 64);
    const U128 a = random.bits(width), b = turn % 3 ? random.bits(width) : random.bits(width) >> 70;
    const I128 sa = extended(a, width), sb = extended(b, width);
    const Pieces x = pieces(a, width), y = pieces(b, width);
    same(w.add(x, y, width), a + b, width);
    same(w.sub(x, y, width), a - b, width);
    same(w.mul(x, y, width), a * b, width);
    same(w.negated(x, width), -a, width);
    same(w.inverted(x, width), ~a, width);
    const auto [q, r] = w.divided(x, y, width);
    same(q, b ? a / b : 0, width), same(r, b ? a % b : 0, width);
    const auto [sq, sr] = w.divided(x, y, width, true);
    same(sq, b ? sb == -1 ? -a : static_cast<U128>(sa / sb) : 0, width);
    same(sr, b && sb != -1 ? static_cast<U128>(sa % sb) : 0, width);
    wrong += w.equal(x, y) != (a == b);
    wrong += w.less(x, y, width, false) != (a < b);
    wrong += w.less(x, y, width, true) != (sa < sb);
    const uint32_t by = static_cast<uint32_t>(random.r() % 140);
    const Pieces count = {by, turn % 50 == 0 ? 1u : 0u};
    const bool all = by >= width || count[1];
    same(w.shifted(x, count, width, Ops::Left), all ? 0 : a << by, width);
    same(w.shifted(x, count, width, Ops::Right), all ? 0 : a >> by, width);
    same(w.shifted(x, count, width, Ops::Arithmetic),
         all ? static_cast<U128>(sa < 0 ? -1 : 0) : static_cast<U128>(sa >> by), width);
    U128 power = 1;
    const uint32_t e = static_cast<uint32_t>(random.r() % 40);
    for (uint32_t k = 0; k < e; ++k) power *= a;
    same(w.power(x, width, false, {e, 0}, 64, false), power, width);
    wrong += w.toReal(x, width, false) != static_cast<double>(a);
    wrong += w.toReal(x, width, true) != static_cast<double>(sa);
    uint32_t clog2 = 0;
    while (a > 1 && clog2 < 128 && (a - 1) >> clog2 != 0) ++clog2;
    wrong += w.clog2(x) != clog2;
    const uint32_t narrow = 1 + static_cast<uint32_t>(random.r() % 127);
    same(w.resized(pieces(low(a, narrow), narrow), narrow, true, 128),
         static_cast<U128>(extended(low(a, narrow), narrow)), 128);
    const double real =
        std::ldexp(static_cast<double>(static_cast<int64_t>(random.r())), static_cast<int>(random.r() % 120) - 60);
    if (std::fabs(real) < 0x1p126)
      same(w.fromReal(real, width), static_cast<U128>(static_cast<I128>(std::round(real))), width);
  }
  CHECK_EQ(wrong, 0);
  // IEEE 1364-2005 Table 5-6: a negative exponent
  const Pieces minusThree = {0xfffffffd, 0xffffffff, 1};
  auto to = [&](int base) {
    return extended(number(w.power(pieces(low(static_cast<U128>(I128(base)), 65), 65), 65, true, minusThree, 65, true)),
                    65);
  };
  CHECK(to(1) == 1 && to(-1) == -1 && to(2) == 0 && to(-7) == 0 && to(0) == 0);
}

TEST(wide_operations_beyond_128_bits_agree_with_each_other) {
  NumberOps o;
  Ops w(o);
  Random random;
  int wrong = 0;
  for (uint32_t width : {129u, 160u, 191u, 256u, 700u, 1024u})
    for (int turn = 0; turn < 40; ++turn) {
      Pieces a, b;
      for (uint32_t k = 0; k < Ops::count(width); ++k) {
        a.push_back(random.r() % 3 ? random.r() & 0xffffffff : 0);
        b.push_back(k < 1 + random.r() % Ops::count(width) ? random.r() & 0xffffffff : 0);
      }
      a = w.cut(a, width), b = w.cut(b, width);
      b[0] |= 1;
      const auto [q, r] = w.divided(a, b, width);
      wrong += w.add(w.mul(q, b, width), r, width) != a || !w.less(r, b, width, false);
      wrong += w.sub(w.add(a, b, width), b, width) != a;
      const Pieces by = {random.r() % width};
      const Pieces up = w.shifted(a, by, width, Ops::Left);
      Pieces two(a.size(), 0);
      two[0] = 2;
      wrong += w.mul(a, w.power(two, width, false, by, 32, false), width) != up;
      wrong += w.shifted(w.shifted(up, by, width, Ops::Right), by, width, Ops::Left) != up;
      const double real = w.toReal(a, width, false);
      if (width < 1000) wrong += w.toReal(w.fromReal(real, width + 1), width + 1, false) != real;
    }
  CHECK_EQ(wrong, 0);
}
