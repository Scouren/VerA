// base/logic.h: four-state vectors against the truth tables of IEEE 1364-2005 clause 5.
#include <random>
#include <vector>

#include "ut.h"
#include "vams/base/logic.h"

using namespace vams;

namespace {

__extension__ typedef unsigned __int128 u128;
__extension__ typedef __int128 i128;

// A vector from its binary text, msb first: "10xz".
LogicVec bits(std::string_view s) {
  LogicVec v(static_cast<uint32_t>(s.size()));
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[s.size() - 1 - i];
    v.setBit(static_cast<uint32_t>(i), c == '0' ? Bit::Zero : c == '1' ? Bit::One : c == 'z' ? Bit::Z : Bit::X);
  }
  return v;
}
std::string str(const LogicVec& v) {
  return lv::toBinary(v);
}
std::string str(Bit b) {
  return std::string(1, bitChar(b));
}

constexpr char kValues[] = {'0', '1', 'x', 'z'};
LogicVec one(char c) {
  return bits(std::string(1, c));
}

// A truth table written as in the standard: rows and columns in the order 0 1 x z.
template <class F>
void checkTable(const char* rows[4], F&& op) {
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      std::string got = str(op(one(kValues[i]), one(kValues[j])));
      CHECK_EQ(got, std::string(1, rows[i][j]));
    }
}

u128 toU128(const LogicVec& v) {
  u128 r = 0;
  for (uint32_t i = v.words(); i-- > 0;) r = (r << 64) | v.a()[i];
  return r;
}
LogicVec fromU128(uint32_t width, u128 x) {
  LogicVec v(width);
  for (uint32_t i = 0; i < v.words(); ++i) v.a()[i] = static_cast<uint64_t>(x >> (64 * i));
  v.normalize();
  return v;
}

}  // namespace

TEST(logic_storage_inline_and_heap) {
  LogicVec small(64, 0xDEADBEEFCAFEF00Dull), wide(200);
  CHECK(small.isInline());
  CHECK(!wide.isInline());
  CHECK_EQ(wide.words(), 4u);
  wide.setBit(199, Bit::One);
  wide.setBit(64, Bit::X);
  wide.setBit(0, Bit::Z);
  CHECK(wide.bit(199) == Bit::One && wide.bit(64) == Bit::X && wide.bit(0) == Bit::Z && wide.bit(100) == Bit::Zero);
  CHECK(wide.bit(200) == Bit::X);  // outside the vector
  LogicVec copy = wide;            // deep copy
  copy.setBit(199, Bit::Zero);
  CHECK(wide.bit(199) == Bit::One);
  LogicVec moved = std::move(copy);
  CHECK_EQ(moved.width(), 200u);
  small = wide;  // inline <- heap
  CHECK(small == wide);
  wide = LogicVec(8, 0x5A);  // heap <- inline
  CHECK_EQ(str(wide), "01011010");
  LogicVec truncated(4, 0xFF);
  CHECK_EQ(truncated.a()[0], 0xFull);  // a value is truncated to the width
  CHECK_EQ(str(LogicVec::fromInt(8, -2)), "11111110");
  CHECK_EQ(str(LogicVec::fromInt(70, -1)), std::string(70, '1'));
  CHECK_EQ(str(LogicVec::filled(5, Bit::Z)), "zzzzz");
}

TEST(logic_bitwise_tables_5_11_to_5_15) {
  const char* andT[4] = {"0000", "01xx", "0xxx", "0xxx"};   // Table 5-11
  const char* orT[4] = {"01xx", "1111", "x1xx", "x1xx"};    // Table 5-12
  const char* xorT[4] = {"01xx", "10xx", "xxxx", "xxxx"};   // Table 5-13
  const char* xnorT[4] = {"10xx", "01xx", "xxxx", "xxxx"};  // Table 5-14
  checkTable(andT, [](const LogicVec& a, const LogicVec& b) { return lv::bitAnd(a, b); });
  checkTable(orT, [](const LogicVec& a, const LogicVec& b) { return lv::bitOr(a, b); });
  checkTable(xorT, [](const LogicVec& a, const LogicVec& b) { return lv::bitXor(a, b); });
  checkTable(xnorT, [](const LogicVec& a, const LogicVec& b) { return lv::bitXnor(a, b); });
  CHECK_EQ(str(lv::bitNot(bits("01xz"))), "10xx");  // Table 5-15
  // Word-wise on a vector that spans words, with all four values in it.
  std::string a(130, '1'), b(130, '0');
  a[3] = 'x';
  b[100] = 'z';
  b[129] = '1';
  std::string wantAnd(130, '0');
  wantAnd[129] = '1';
  wantAnd[100] = 'x';
  CHECK_EQ(str(lv::bitAnd(bits(a), bits(b))), wantAnd);
  CHECK(lv::bitNot(bits(a)).bit(130) == Bit::X);   // nothing beyond the width
  CHECK(lv::bitNot(LogicVec(70)).a()[1] == 0x3F);  // the top word stays masked
}

TEST(logic_reduction_table_5_16) {
  struct Row {
    const char* operand;
    const char *andR, *nandR, *orR, *norR, *xorR, *xnorR;
  };
  const Row rows[] = {
      // Table 5-16 and its x/z extension (5.1.11)
      {"0000", "0", "1", "0", "1", "0", "1"}, {"1111", "1", "0", "1", "0", "0", "1"},
      {"0110", "0", "1", "1", "0", "0", "1"}, {"1000", "0", "1", "1", "0", "1", "0"},
      {"1x11", "x", "x", "1", "0", "x", "x"}, {"0x00", "0", "1", "x", "x", "x", "x"},
      {"z111", "x", "x", "1", "0", "x", "x"}, {"zz", "x", "x", "x", "x", "x", "x"},
  };
  for (const Row& r : rows) {
    LogicVec v = bits(r.operand);
    CHECK_EQ(str(lv::redAnd(v)), r.andR);
    CHECK_EQ(str(lv::invert(lv::redAnd(v))), r.nandR);
    CHECK_EQ(str(lv::redOr(v)), r.orR);
    CHECK_EQ(str(lv::invert(lv::redOr(v))), r.norR);
    CHECK_EQ(str(lv::redXor(v)), r.xorR);
    CHECK_EQ(str(lv::invert(lv::redXor(v))), r.xnorR);
  }
  LogicVec wide = LogicVec::filled(129, Bit::One);
  CHECK(lv::redAnd(wide) == Bit::One);
  wide.setBit(128, Bit::Zero);
  CHECK(lv::redAnd(wide) == Bit::Zero);
  CHECK(lv::redXor(wide) == Bit::Zero);  // 128 ones
}

TEST(logic_logical_operators_5_1_9) {
  CHECK(lv::truth(bits("0000")) == Bit::Zero);
  CHECK(lv::truth(bits("0100")) == Bit::One);
  CHECK(lv::truth(bits("0x00")) == Bit::X);
  CHECK(lv::truth(bits("1x00")) == Bit::One);  // a known 1 decides
  CHECK(lv::truth(bits("z")) == Bit::X);
  const Bit v[3] = {Bit::Zero, Bit::One, Bit::X};
  const char* andT[3] = {"000", "01x", "0xx"};
  const char* orT[3] = {"01x", "111", "x1x"};
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) {
      CHECK_EQ(str(lv::logAnd(v[i], v[j])), std::string(1, andT[i][j]));
      CHECK_EQ(str(lv::logOr(v[i], v[j])), std::string(1, orT[i][j]));
    }
  CHECK(lv::invert(Bit::X) == Bit::X && lv::invert(Bit::Z) == Bit::X && lv::invert(Bit::One) == Bit::Zero);
}

TEST(logic_arithmetic_5_1_5) {
  auto v8 = [](int64_t x) {
    return LogicVec::fromInt(8, x);
  };
  CHECK_EQ(str(lv::add(v8(200), v8(100))), str(v8(300 & 255)));  // wraps to the width
  CHECK_EQ(str(lv::sub(v8(3), v8(5))), "11111110");
  CHECK_EQ(str(lv::neg(v8(1))), "11111111");
  CHECK_EQ(str(lv::mul(v8(17), v8(15))), str(v8(255)));
  // Table 5-5: division truncates toward zero, the modulus has the sign of the first operand.
  CHECK(lv::div(v8(11), v8(3), false) == v8(3));
  CHECK(lv::mod(v8(11), v8(3), false) == v8(2));
  CHECK(lv::mod(v8(12), v8(3), false) == v8(0));
  CHECK(lv::mod(v8(-10), v8(3), true) == v8(-1));
  CHECK(lv::mod(v8(11), v8(-3), true) == v8(2));
  CHECK(lv::mod(v8(-4), v8(-3), true) == v8(-1));
  CHECK(lv::div(v8(-7), v8(2), true) == v8(-3));
  CHECK(lv::div(v8(7), v8(-2), true) == v8(-3));
  CHECK(lv::div(v8(-7), v8(-2), true) == v8(3));
  CHECK(lv::div(v8(-7), v8(2), false) == v8(249 / 2));  // unsigned: -7 is 249
  CHECK(lv::div(v8(-128), v8(-1), true) == v8(-128));   // the one overflow of two's complement division
  // Any x or z bit, and a zero divisor, make the whole result x.
  CHECK_EQ(str(lv::add(bits("0000x000"), v8(1))), "xxxxxxxx");
  CHECK_EQ(str(lv::mul(v8(0), bits("zzzzzzzz"))), "xxxxxxxx");
  CHECK_EQ(str(lv::neg(bits("0000000z"))), "xxxxxxxx");
  CHECK_EQ(str(lv::div(v8(5), v8(0), false)), "xxxxxxxx");
  CHECK_EQ(str(lv::mod(v8(5), v8(0), true)), "xxxxxxxx");
}

TEST(logic_wide_arithmetic_matches_128_bit_integers) {
  std::mt19937_64 rng(42);
  for (uint32_t width : {65u, 100u, 127u, 128u}) {
    u128 mask = width == 128 ? ~static_cast<u128>(0) : ((static_cast<u128>(1) << width) - 1);
    for (int i = 0; i < 300; ++i) {
      u128 x = ((static_cast<u128>(rng()) << 64) | rng()) & mask;
      u128 y = ((static_cast<u128>(rng()) << 64) | rng()) & mask;
      if (i % 3 == 0) y >>= (rng() % width);  // divisors of every size
      LogicVec a = fromU128(width, x), b = fromU128(width, y);
      CHECK(toU128(lv::add(a, b)) == ((x + y) & mask));
      CHECK(toU128(lv::sub(a, b)) == ((x - y) & mask));
      CHECK(toU128(lv::mul(a, b)) == ((x * y) & mask));
      if (y != 0) {
        CHECK(toU128(lv::div(a, b, false)) == x / y);
        CHECK(toU128(lv::mod(a, b, false)) == x % y);
      }
      CHECK_EQ(lv::compare(a, b, false), x < y ? -1 : x > y ? 1 : 0);
      if (width == 128 && y != 0) {  // signed, against __int128
        i128 sx = static_cast<i128>(x), sy = static_cast<i128>(y);
        if (!(sx == (static_cast<i128>(1) << 127) && sy == -1)) {
          CHECK(toU128(lv::div(a, b, true)) == static_cast<u128>(sx / sy));
          CHECK(toU128(lv::mod(a, b, true)) == static_cast<u128>(sx % sy));
        }
        CHECK_EQ(lv::compare(a, b, true), sx < sy ? -1 : sx > sy ? 1 : 0);
      }
    }
  }
}

TEST(logic_power_table_5_6) {
  auto s8 = [](int64_t x) {
    return LogicVec::fromInt(8, x);
  };
  auto p = [&](int64_t x, int64_t y) {
    return lv::pow(s8(x), true, s8(y), true);
  };
  // op2 positive
  CHECK(p(-3, 3) == s8(-27));
  CHECK(p(-1, 3) == s8(-1));
  CHECK(p(-1, 2) == s8(1));
  CHECK(p(0, 3) == s8(0));
  CHECK(p(1, 5) == s8(1));
  CHECK(p(3, 4) == s8(81));
  // op2 zero: always 1
  for (int64_t x : {-3, -1, 0, 1, 3}) CHECK(p(x, 0) == s8(1));
  // op2 negative
  CHECK(p(-3, -2) == s8(0));
  CHECK(p(-1, -3) == s8(-1));
  CHECK(p(-1, -2) == s8(1));
  CHECK_EQ(str(p(0, -1)), "xxxxxxxx");
  CHECK(p(1, -4) == s8(1));
  CHECK(p(3, -2) == s8(0));
  // Unsigned operands are never negative; the result wraps to the width of the first.
  CHECK(lv::pow(LogicVec(8, 2), false, LogicVec(8, 10), false) == LogicVec(8, 1024 & 255));
  // (-1)**odd in two's complement
  CHECK(lv::pow(LogicVec(8, 255), false, LogicVec(8, 255), false) == LogicVec(8, 255));
  CHECK(lv::pow(LogicVec(100, 3), false, LogicVec(8, 40), false) ==
        fromU128(100, static_cast<u128>(12157665459056928801ull)));
  CHECK_EQ(str(lv::pow(bits("0000001x"), false, LogicVec(8, 2), false)), "xxxxxxxx");
  CHECK_EQ(str(lv::pow(LogicVec(8, 2), false, bits("z"), false)), "xxxxxxxx");
}

TEST(logic_relational_and_equality_5_1_7_5_1_8) {
  auto v = [](int64_t x) {
    return LogicVec::fromInt(4, x);
  };
  CHECK(lv::lt(v(3), v(5), false) == Bit::One);
  CHECK(lv::lt(v(-1), v(5), true) == Bit::One);    // signed: -1 < 5
  CHECK(lv::lt(v(-1), v(5), false) == Bit::Zero);  // unsigned: 15 > 5
  CHECK(lv::le(v(5), v(5), false) == Bit::One);
  CHECK(lv::lt(bits("10x0"), v(1), false) == Bit::X);  // any unknown bit: x
  CHECK(lv::le(v(1), bits("000z"), true) == Bit::X);
  // == and !=: decided by known bits that differ, else x when anything is unknown.
  CHECK(lv::eq(bits("1010"), bits("1010")) == Bit::One);
  CHECK(lv::eq(bits("1010"), bits("1011")) == Bit::Zero);
  CHECK(lv::eq(bits("101x"), bits("1010")) == Bit::X);
  CHECK(lv::eq(bits("001x"), bits("1010")) == Bit::Zero);  // bit 3 differs whatever the x is
  CHECK(lv::eq(bits("zzzz"), bits("zzzz")) == Bit::X);
  // === and !==: x and z compare as values, the result is never x.
  CHECK(lv::caseEq(bits("10xz"), bits("10xz")));
  CHECK(!lv::caseEq(bits("10xz"), bits("10zz")));
  CHECK(!lv::caseEq(bits("10x0"), bits("1000")));
  // casez: z (written ? too) on either side matches anything; casex: x as well.
  CHECK(lv::caseMatch(bits("1010"), bits("1zz0"), true, false));
  CHECK(lv::caseMatch(bits("zz10"), bits("0110"), true, false));
  CHECK(!lv::caseMatch(bits("1010"), bits("1xx0"), true, false));  // x is not a wildcard for casez
  CHECK(lv::caseMatch(bits("1x10"), bits("1x10"), true, false));   // ... but x matches x
  CHECK(lv::caseMatch(bits("1010"), bits("1xz0"), true, true));
  CHECK(!lv::caseMatch(bits("1010"), bits("0xz0"), true, true));
  CHECK(!lv::caseMatch(bits("10z0"), bits("1000"), false, false));  // plain case: exact
}

TEST(logic_shifts_5_1_12) {
  CHECK_EQ(str(lv::shl(bits("0001"), 2)), "0100");  // the standard's example: 4'b0001 << 2
  CHECK_EQ(str(lv::shr(bits("1000"), 2)), "0010");
  CHECK_EQ(str(lv::ashr(bits("1000"), 2)), "1110");  // 4'sb1000 >>> 2
  CHECK_EQ(str(lv::ashr(bits("0100"), 2)), "0001");
  CHECK_EQ(str(lv::ashr(bits("x100"), 1)), "xx10");  // the sign bit is copied, whatever it is
  CHECK_EQ(str(lv::ashr(bits("z100"), 5)), "zzzz");
  CHECK_EQ(str(lv::shl(bits("1x0z"), 1)), "x0z0");
  CHECK_EQ(str(lv::shl(bits("1111"), 4)), "0000");  // everything shifted out
  CHECK_EQ(str(lv::shr(bits("1111"), 99)), "0000");
  CHECK_EQ(str(lv::shl(bits("1111"), 0)), "1111");
  LogicVec wide = LogicVec(130, 1);
  LogicVec up = lv::shl(wide, 129);
  CHECK(up.bit(129) == Bit::One && up.a()[0] == 0 && up.a()[1] == 0);
  CHECK(lv::shr(up, 129) == wide);
  CHECK_EQ(str(lv::ashr(up, 65)).substr(0, 66), std::string(66, '1'));
}

TEST(logic_concatenation_and_selects_5_1_14_5_2) {
  std::vector<LogicVec> parts = {bits("10"), bits("xz"), bits("0")};
  CHECK_EQ(str(lv::concat(parts)), "10xz0");
  CHECK_EQ(str(lv::replicate(bits("1xz"), 3)), "1xz1xz1xz");
  CHECK_EQ(lv::replicate(bits("1"), 0).width(), 0u);
  LogicVec wideParts[2] = {LogicVec::filled(70, Bit::One), LogicVec::filled(70, Bit::Z)};
  LogicVec w = lv::concat(wideParts);
  CHECK(w.width() == 140 && w.bit(139) == Bit::One && w.bit(70) == Bit::One && w.bit(69) == Bit::Z &&
        w.bit(0) == Bit::Z);
  // Selects: bits outside the vector read as x (5.2.1).
  LogicVec v = bits("10110100");
  CHECK_EQ(str(lv::select(v, 2, 4)), "1101");
  CHECK_EQ(str(lv::select(v, 6, 4)), "xx10");
  CHECK_EQ(str(lv::select(v, -2, 4)), "00xx");
  CHECK_EQ(str(lv::select(v, 8, 3)), "xxx");
  CHECK_EQ(str(lv::select(v, -5, 3)), "xxx");
  CHECK_EQ(str(lv::select(w, 68, 4)), "11zz");
  // Part writes drop what falls outside.
  LogicVec d = bits("00000000");
  lv::assignPart(d, 2, bits("1x1"));
  CHECK_EQ(str(d), "0001x100");
  lv::assignPart(d, 6, bits("1111"));
  CHECK_EQ(str(d), "1101x100");
  lv::assignPart(d, -2, bits("z11z"));
  CHECK_EQ(str(d), "1101x1z1");
  lv::assignPart(d, 20, bits("1"));
  CHECK_EQ(str(d), "1101x1z1");
}

// Fields of every kind of place: across words, from and to the middle of one, partly outside.
TEST(logic_fields_match_the_bits_one_by_one) {
  std::mt19937_64 rng(5);
  auto random = [&](uint32_t width) {
    LogicVec v(width);
    for (uint32_t i = 0; i < width; ++i) v.setBit(i, static_cast<Bit>(rng() & 3));
    return v;
  };
  for (int round = 0; round < 20000; ++round) {
    const LogicVec from = random(static_cast<uint32_t>(rng() % 330)), to = random(static_cast<uint32_t>(rng() % 330));
    const int64_t lo = static_cast<int64_t>(rng() % 400) - 60;
    const LogicVec part = lv::select(from, lo, to.width());
    LogicVec bit(to.width()), assigned = to, want = to;
    for (uint32_t i = 0; i < to.width(); ++i) {
      const int64_t at = lo + i;
      bit.setBit(i, at < 0 || at >= from.width() ? Bit::X : from.bit(static_cast<uint32_t>(at)));
    }
    CHECK(part == bit);
    lv::assignPart(assigned, lo, from);
    for (uint32_t i = 0; i < from.width(); ++i)
      if (lo + i >= 0 && lo + i < to.width()) want.setBit(static_cast<uint32_t>(lo + i), from.bit(i));
    CHECK(assigned == want);
  }
}

TEST(logic_conditional_merge_table_5_21) {
  const char* rows[4] = {"0xxx", "x1xx", "xxxx", "xxxx"};  // ?: with an ambiguous condition
  checkTable(rows, [](const LogicVec& a, const LogicVec& b) { return lv::merge(a, b); });
  CHECK_EQ(str(lv::merge(bits("1100"), bits("1010"))), "1xx0");
}

TEST(logic_resize_extends_with_sign_zero_or_unknown) {
  CHECK_EQ(str(lv::resize(bits("1010"), 8, false)), "00001010");
  CHECK_EQ(str(lv::resize(bits("1010"), 8, true)), "11111010");
  CHECK_EQ(str(lv::resize(bits("0010"), 8, true)), "00000010");
  CHECK_EQ(str(lv::resize(bits("x010"), 8, true)), "xxxxx010");
  CHECK_EQ(str(lv::resize(bits("z010"), 8, true)), "zzzzz010");
  CHECK_EQ(str(lv::resize(bits("z010"), 8, false)), "0000z010");
  CHECK_EQ(str(lv::resize(bits("11010110"), 4, true)), "0110");  // truncation keeps the low bits
  CHECK_EQ(str(lv::resize(bits("1"), 130, true)), std::string(130, '1'));
  CHECK_EQ(lv::resize(bits("1"), 0, false).width(), 0u);
}

TEST(logic_conversions_4_8_2) {
  uint64_t u = 0;
  int64_t s = 0;
  CHECK(lv::toUint64(LogicVec(8, 200), u) && u == 200);
  CHECK(!lv::toUint64(bits("1x"), u));
  CHECK(!lv::toUint64(lv::shl(LogicVec(70, 1), 65), u));  // needs more than 64 bits
  CHECK(lv::toInt64(LogicVec(8, 200), true, s) && s == -56);
  CHECK(lv::toInt64(LogicVec(8, 200), false, s) && s == 200);
  CHECK(lv::toInt64(LogicVec::fromInt(100, -5), true, s) && s == -5);
  CHECK(!lv::toInt64(lv::shl(LogicVec(100, 1), 80), true, s));
  CHECK_EQ(lv::toReal(LogicVec(8, 200), false), 200.0);
  CHECK_EQ(lv::toReal(LogicVec(8, 200), true), -56.0);
  CHECK_EQ(lv::toReal(bits("1x1z"), false), 10.0);  // x and z count as 0
  CHECK_EQ(lv::toReal(lv::shl(LogicVec(100, 1), 80), false), 1208925819614629174706176.0);
  // rounded once: 2^118 + 2^65 lies between two reals and takes the even one, with a 1 below it the upper one
  const LogicVec half = lv::bitOr(lv::shl(LogicVec(130, 1), 118), lv::shl(LogicVec(130, 1), 65));
  CHECK_EQ(lv::toReal(half, false), 0x1p118);
  CHECK_EQ(lv::toReal(lv::bitOr(half, LogicVec(130, 1)), false), 0x1.0000000000001p118);
  // Real to integer rounds to nearest, ties away from zero.
  CHECK(lv::fromReal(1.5, 8) == LogicVec(8, 2));
  CHECK(lv::fromReal(2.5, 8) == LogicVec(8, 3));
  CHECK(lv::fromReal(-1.5, 8) == LogicVec::fromInt(8, -2));
  CHECK(lv::fromReal(0.49, 8) == LogicVec(8, 0));
  CHECK(lv::fromReal(-0.5, 8) == LogicVec::fromInt(8, -1));
  CHECK(lv::fromReal(300.0, 8) == LogicVec(8, 300 & 255));
  CHECK(lv::fromReal(1208925819614629174706176.0, 100) == lv::shl(LogicVec(100, 1), 80));
  CHECK(lv::fromReal(-1208925819614629174706176.0, 100) == lv::neg(lv::shl(LogicVec(100, 1), 80)));
}

TEST(logic_text_17_1_1) {
  CHECK_EQ(lv::toBinary(bits("10xz")), "10xz");
  // A digit whose bits are all x is x, all z is z; mixed with known bits: X or Z (17.1.1.5).
  CHECK_EQ(lv::toHex(bits("1010xxxxzzzz1x10zz01")), "axzXZ");
  CHECK_EQ(lv::toHex(bits("xz")), "X");
  CHECK_EQ(lv::toHex(bits("110101")), "35");  // the top digit has two bits
  CHECK_EQ(lv::toOctal(bits("110101")), "65");
  CHECK_EQ(lv::toOctal(bits("1xxxzzz0z1")), "1xzZ");
  CHECK_EQ(lv::toDecimal(LogicVec(8, 200), false), "200");
  CHECK_EQ(lv::toDecimal(LogicVec(8, 200), true), "-56");
  CHECK_EQ(lv::toDecimal(bits("xxxx"), false), "x");
  CHECK_EQ(lv::toDecimal(bits("zzzz"), false), "z");
  CHECK_EQ(lv::toDecimal(bits("10x0"), false), "X");
  CHECK_EQ(lv::toDecimal(bits("10z0"), false), "Z");
  CHECK_EQ(lv::toDecimal(bits("1xz0"), false), "X");
  CHECK_EQ(lv::toDecimal(lv::shl(LogicVec(100, 1), 99), false), "633825300114114700748351602688");
  CHECK_EQ(lv::toDecimal(lv::shl(LogicVec(100, 1), 99), true), "-633825300114114700748351602688");
  CHECK_EQ(lv::toDecimal(LogicVec::fromInt(200, -1), true), "-1");
  CHECK_EQ(lv::toDecimal(fromU128(128, static_cast<u128>(1000000000000000000ull) * 1000000000000000000ull), false),
           "1000000000000000000000000000000000000");
  // Strings: 8 bits per character, the first character in the most significant byte.
  LogicVec hi = LogicVec::fromString("Hi");
  CHECK_EQ(hi.width(), 16u);
  CHECK_EQ(lv::toHex(hi), "4869");
  CHECK_EQ(lv::toChars(hi), "Hi");
  CHECK_EQ(LogicVec::fromString("").width(), 8u);
  CHECK_EQ(lv::toChars(lv::resize(hi, 32, false)), std::string("\0\0Hi", 4));
}

TEST(logic_literal_digits_3_5_1) {
  LogicVec v;
  char bad = 0;
  CHECK(lv::parseDigits("1010", 2, v, bad) && str(v) == "1010");
  CHECK(lv::parseDigits("1x_z?", 2, v, bad) && str(v) == "1xzz");
  CHECK(lv::parseDigits("17", 8, v, bad) && str(v) == "001111");
  CHECK(lv::parseDigits("fX_z0", 16, v, bad) && str(v) == "1111xxxxzzzz0000");
  CHECK(lv::parseDigits("dead_BEEF", 16, v, bad) && v == LogicVec(32, 0xDEADBEEF));
  CHECK(lv::parseDigits("255", 10, v, bad) && v == LogicVec(8, 255));
  CHECK(lv::parseDigits("0", 10, v, bad) && v == LogicVec(1, 0));
  CHECK(lv::parseDigits("1_000", 10, v, bad) && v == LogicVec(10, 1000));
  CHECK(lv::parseDigits("x", 10, v, bad) && str(v) == "x");
  CHECK(lv::parseDigits("z_", 10, v, bad) && str(v) == "z");
  CHECK(lv::parseDigits("?", 10, v, bad) && str(v) == "z");
  // 2**128 - 1
  CHECK(lv::parseDigits("340282366920938463463374607431768211455", 10, v, bad) && v == LogicVec::filled(128, Bit::One));
  CHECK(!lv::parseDigits("12", 2, v, bad) && bad == '2');
  CHECK(!lv::parseDigits("8", 8, v, bad) && bad == '8');
  CHECK(!lv::parseDigits("1g", 16, v, bad) && bad == 'g');
  CHECK(!lv::parseDigits("1x", 10, v, bad) && bad == 'x');  // a decimal number has no x digit beside others
}
