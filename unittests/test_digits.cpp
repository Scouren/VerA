// base/digits.h against digits made one by one, by the rules of IEEE 1364-2005 17.1.1.4 and 17.1.1.5.
#include <random>
#include <string>
#include <vector>

#include "ut.h"
#include "vams/base/digits.h"
#include "vams/base/logic.h"

using namespace vams;

namespace {

std::mt19937_64 random64(7);

// Of any width up to 300 bits, with or without unknown bits, often with zeros at the top.
LogicVec someVector() {
  const uint32_t width =
      random64() % 3 ? static_cast<uint32_t>(random64() % 66 + 1) : static_cast<uint32_t>(random64() % 300 + 1);
  LogicVec v(width);
  const uint64_t style = random64() % 6;
  for (uint32_t i = 0; i < width; ++i) {
    const uint64_t r = random64();
    v.setBit(i, style < 2    ? Bit(r & 1)
                : style == 2 ? Bit(r & 3)
                : style == 3 ? Bit::X
                : style == 4 ? Bit::Z
                : r % 16     ? Bit(r >> 4 & 1)
                             : Bit(r >> 4 & 3));
  }
  if (random64() % 2)
    for (uint32_t i = static_cast<uint32_t>(random64() % width); i < width; ++i) v.setBit(i, Bit::Zero);
  return v;
}

// The digit of `bits` bits from `lo` on; of more than four, only if some are unknown.
char oneDigit(const LogicVec& v, uint32_t lo, uint32_t bits) {
  uint32_t value = 0, x = 0, z = 0, n = 0;
  for (uint32_t i = lo; i < lo + bits && i < v.width(); ++i, ++n) {
    const Bit b = v.bit(i);
    value |= uint32_t(b == Bit::One) << (i - lo) % 4, x += b == Bit::X, z += b == Bit::Z;
  }
  return !x && !z ? "0123456789abcdef"[value % 16] : x == n ? 'x' : z == n ? 'z' : x ? 'X' : 'Z';
}

std::string digitByDigit(const LogicVec& v, uint32_t bits) {
  std::string s;
  for (uint32_t d = (v.width() + bits - 1) / bits; d-- > 0;) s += oneDigit(v, d * bits, bits);
  return s;
}

// Doubles a decimal text for each bit.
std::string longDecimal(const LogicVec& v) {
  std::string s = "0";
  for (uint32_t i = v.width(); i-- > 0;) {
    int carry = v.bit(i) == Bit::One;
    for (size_t k = s.size(); k-- > 0;) {
      const int d = (s[k] - '0') * 2 + carry;
      s[k] = static_cast<char>('0' + d % 10), carry = d / 10;
    }
    if (carry) s.insert(s.begin(), '1');
  }
  return s;
}

}  // namespace

TEST(digits_of_every_base_are_those_made_one_by_one) {
  for (int round = 0; round < 20000; ++round) {
    const LogicVec v = someVector();
    CHECK_EQ(lv::toBinary(v), digitByDigit(v, 1));
    CHECK_EQ(lv::toOctal(v), digitByDigit(v, 3));
    CHECK_EQ(lv::toHex(v), digitByDigit(v, 4));
    const std::string whole(1, oneDigit(v, 0, v.width()));
    CHECK_EQ(lv::toDecimal(v, false), v.hasUnknown() ? whole : longDecimal(v));
    const bool below = v.msb() == Bit::One && !v.hasUnknown();
    CHECK_EQ(lv::toDecimal(v, true), v.hasUnknown() ? whole : below ? "-" + longDecimal(lv::neg(v)) : longDecimal(v));
  }
}

TEST(digits_at_the_ends_of_their_ranges) {
  for (uint32_t width : {1u, 63u, 64u, 65u, 127u, 128u, 129u, 192u, 4096u}) {
    const LogicVec ones = LogicVec::filled(width, Bit::One), zero(width);
    CHECK_EQ(lv::toDecimal(ones, false), longDecimal(ones));
    CHECK_EQ(lv::toDecimal(ones, true), std::string("-1"));
    CHECK_EQ(lv::toDecimal(zero, true), std::string("0"));
    LogicVec top(width);
    top.setBit(width - 1, Bit::One);
    CHECK_EQ(lv::toDecimal(top, true), "-" + longDecimal(top));
    CHECK_EQ(digits::significant(top.a(), top.b(), top.words()), width);
    CHECK_EQ(digits::significant(zero.a(), zero.b(), zero.words()), 0u);
  }
}
