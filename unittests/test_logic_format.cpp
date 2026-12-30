// sim/logic_format.h and sim/dist.h: the display rules of IEEE 1364-2005 17.1.1 on
// four-state values, and the random number algorithm of 17.9.3.
#include <string>
#include <vector>

#include "ut.h"
#include "vams/sim/dist.h"
#include "vams/sim/format.h"
#include "vams/sim/logic_format.h"

using namespace vams;

namespace {

LogicVec bits(std::string_view s) {
  LogicVec v(static_cast<uint32_t>(s.size()));
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[s.size() - 1 - i];
    v.setBit(static_cast<uint32_t>(i), c == '0' ? Bit::Zero : c == '1' ? Bit::One : c == 'z' ? Bit::Z : Bit::X);
  }
  return v;
}

std::string timeText(double value, const LogicFormatContext& ctx, bool hasWidth, uint32_t width) {
  std::string out;
  appendTime(out, value, ctx, hasWidth, width);
  return out;
}

// The line of a call that is read and printed at once.
std::string shown(std::span<const LogicArg> args, const LogicFormatContext& ctx,
                  std::vector<std::string>* issues = nullptr) {
  const LogicFormat f = LogicFormat::ofDisplay(args, ctx);
  TextBuffer out;
  f.append(args, ctx, out);
  if (issues) *issues = f.issues;
  return std::string(out.view());
}

std::string show(std::string_view format, const std::vector<LogicArg>& operands, char radix = 'd') {
  std::vector<LogicArg> args;
  args.push_back(LogicArg::literal(format));
  args.insert(args.end(), operands.begin(), operands.end());
  LogicFormatContext ctx;
  ctx.radix = radix;
  ctx.hierName = "top.u1";
  return shown(args, ctx);
}

}  // namespace

TEST(decimal_fields_are_sized_for_the_largest_value) {
  // 17.1.1.3: %d of an n-bit operand is as wide as the largest n-bit number.
  CHECK_EQ(decimalFieldWidth(1, false), 1u);
  CHECK_EQ(decimalFieldWidth(4, false), 2u);    // 15
  CHECK_EQ(decimalFieldWidth(8, false), 3u);    // 255
  CHECK_EQ(decimalFieldWidth(10, false), 4u);   // 1023
  CHECK_EQ(decimalFieldWidth(32, false), 10u);  // 4294967295
  CHECK_EQ(decimalFieldWidth(64, false), 20u);
  CHECK_EQ(decimalFieldWidth(8, true), 4u);    // -128
  CHECK_EQ(decimalFieldWidth(32, true), 11u);  // -2147483648
  LogicVec v(8, 5);
  CHECK_EQ(show("[%d]", {LogicArg::vector(v, false)}), "[  5]");
  CHECK_EQ(show("[%0d]", {LogicArg::vector(v, false)}), "[5]");
  CHECK_EQ(show("[%5d]", {LogicArg::vector(v, false)}), "[    5]");
  CHECK_EQ(show("[%-5d]", {LogicArg::vector(v, false)}), "[5    ]");
  CHECK_EQ(show("[%05d]", {LogicArg::vector(v, false)}), "[00005]");
  LogicVec m = LogicVec::fromInt(8, -5);
  CHECK_EQ(show("[%d]", {LogicArg::vector(m, true)}), "[  -5]");
  CHECK_EQ(show("[%d]", {LogicArg::vector(m, false)}), "[251]");
  CHECK_EQ(show("[%04d]", {LogicArg::vector(m, true)}), "[-005]");
}

TEST(unknown_digits_follow_17_1_1_4) {
  // All bits x -> x, all z -> z, some x -> X, some z and no x -> Z.
  LogicVec v = bits("xxxxzzzzx01z");
  CHECK_EQ(show("%h", {LogicArg::vector(v, false)}), "xzX");
  CHECK_EQ(show("%o", {LogicArg::vector(v, false)}), "xXXZ");
  CHECK_EQ(show("%b", {LogicArg::vector(v, false)}), "xxxxzzzzx01z");
  CHECK_EQ(show("%d", {LogicArg::vector(v, false)}), "   X");
  LogicVec z = bits("zzzz"), x = bits("xxxx"), some = bits("01z1");
  CHECK_EQ(show("%d|%d|%d", {LogicArg::vector(z, false), LogicArg::vector(x, false), LogicArg::vector(some, false)}),
           " z| x| Z");
  CHECK_EQ(show("%h|%h", {LogicArg::vector(some, false), LogicArg::vector(z, false)}), "Z|z");
}

TEST(radix_conversions_keep_leading_zeros_unless_asked) {
  LogicVec v(12, 0x00f);
  CHECK_EQ(show("%h %o %b", {LogicArg::vector(v, false), LogicArg::vector(v, false), LogicArg::vector(v, false)}),
           "00f 0017 000000001111");
  CHECK_EQ(show("%0h %0o %0b", {LogicArg::vector(v, false), LogicArg::vector(v, false), LogicArg::vector(v, false)}),
           "f 17 1111");
  LogicVec zero(12, 0);
  CHECK_EQ(show("%0h", {LogicArg::vector(zero, false)}), "0");
  // The same call for other values.
  const LogicVec one = bits("1"), unknown = bits("x");
  std::vector<LogicArg> again = {LogicArg::literal("%b%0d%%"), LogicArg::vector(one, false),
                                 LogicArg::vector(v, false)};
  const LogicFormat line = LogicFormat::ofDisplay(again, {});
  TextBuffer twice;
  line.append(again, {}, twice);
  again[1] = LogicArg::vector(unknown, false), again[2] = LogicArg::vector(zero, false);
  line.append(again, {}, twice);
  CHECK_EQ(twice.view(), "115%x0%");
  // Default radix of the b/o/h task variants.
  LogicFormatContext ctx;
  ctx.radix = 'h';
  std::vector<LogicArg> args = {LogicArg::vector(v, false), LogicArg{}, LogicArg::vector(v, false)};
  CHECK_EQ(shown(args, ctx), "00f 00f");  // a null argument is one space
}

TEST(strings_and_characters) {
  LogicVec s = LogicVec::fromString("ab");
  LogicVec wide = lv::resize(s, 40, false);
  CHECK_EQ(show("[%s]", {LogicArg::vector(s, false)}), "[ab]");
  CHECK_EQ(show("[%s]", {LogicArg::vector(wide, false)}), "[   ab]");  // as wide as the operand, in characters
  CHECK_EQ(show("[%0s]", {LogicArg::vector(wide, false)}), "[ab]");
  CHECK_EQ(show("[%6s]", {LogicArg::vector(s, false)}), "[    ab]");
  CHECK_EQ(show("[%-6s]", {LogicArg::vector(s, false)}), "[ab    ]");
  CHECK_EQ(show("[%s]", {LogicArg::literal("lit")}), "[lit]");
  LogicVec c(8, 'Q');
  CHECK_EQ(show("%c%%%m", {LogicArg::vector(c, false)}), "Q%top.u1");
  // The value of a string variable is text, whatever is in it.
  std::vector<LogicArg> args = {LogicArg::literal("ab%d")};
  args[0].verbatim = true;
  CHECK_EQ(shown(args, {}), "ab%d");
}

TEST(reals_and_missing_arguments) {
  CHECK_EQ(show("%f %e %g %.2f", {LogicArg::realValue(1.5), LogicArg::realValue(1.5), LogicArg::realValue(1.5),
                                  LogicArg::realValue(1.5)}),
           "1.500000 1.500000e+00 1.5 1.50");
  LogicVec v(8, 3);
  // an integer operand of a real conversion is converted
  CHECK_EQ(show("%f", {LogicArg::vector(v, false)}), "3.000000");
  CHECK_EQ(show("%d", {LogicArg::realValue(2.5)}), "                   3");  // and a real one is rounded (4.8.2)
  std::vector<std::string> issues;
  std::vector<LogicArg> args = {LogicArg::literal("a=%d b=%d"), LogicArg::vector(v, false)};
  LogicFormatContext ctx;
  CHECK_EQ(shown(args, ctx, &issues), "a=  3 b=");
  CHECK_EQ(issues.size(), size_t(1));
}

TEST(times_are_scaled_by_timeformat) {
  // 17.3.2: with no $timeformat, %t shows the time in steps of the simulation precision,
  // at least 20 characters wide.
  LogicFormatContext ctx;
  ctx.timeUnit = -9;
  ctx.precision = -11;
  CHECK_EQ(timeText(1.25, ctx, false, 0), "                 125");
  CHECK_EQ(timeText(1.25, ctx, true, 0), "125");
  ctx.timeFormatSet = true;
  ctx.tfUnit = -9, ctx.tfPrecision = 2, ctx.tfWidth = 10, ctx.tfSuffix = " ns";
  CHECK_EQ(timeText(1.25, ctx, false, 0), "   1.25 ns");
  CHECK_EQ(timeText(1.25, ctx, true, 0), "1.25 ns");
}

TEST(strengths_use_the_mnemonics_of_17_1_1_5) {
  CHECK_EQ(strengthText(-6, -6), "St0");
  CHECK_EQ(strengthText(6, 6), "St1");
  CHECK_EQ(strengthText(5, 5), "Pu1");
  CHECK_EQ(strengthText(-3, -3), "We0");
  CHECK_EQ(strengthText(7, 7), "Su1");
  CHECK_EQ(strengthText(0, 0), "HiZ");
  CHECK_EQ(strengthText(-6, 6), "StX");
  CHECK_EQ(strengthText(-6, 5), "65X");  // strong 0 against pull 1: both strengths as digits
  CHECK_EQ(strengthText(-6, 0), "StL");  // 0 or high impedance
  CHECK_EQ(strengthText(0, 5), "PuH");
}

TEST(escapes_of_a_string_literal) {
  CHECK_EQ(unescapeString("a\\nb\\tc\\\\d\\\"e"), "a\nb\tc\\d\"e");
  CHECK_EQ(unescapeString("\\101\\7x"), std::string("A\ax"));
  CHECK_EQ(unescapeString("100%%"), "100%%");  // left for the formatter
}

TEST(random_follows_the_algorithm_of_17_9_3) {
  // The sequence every conforming simulator draws from seed 0.
  int32_t seed = 0;
  const uint32_t want[] = {0x12153524u, 0xc0895e81u, 0x8484d609u, 0xb1f05663u, 0x06b97b0du};
  for (uint32_t w : want) CHECK_EQ(static_cast<uint32_t>(dist::random(seed)), w);
  // The seed moves by the linear congruence 69069 * seed + 1.
  int32_t s2 = 1;
  dist::random(s2);
  CHECK_EQ(s2, 69070);
}

TEST(distributions_stay_in_their_domain) {
  int32_t seed = 7;
  for (int i = 0; i < 2000; ++i) {
    int32_t v = dist::uniform(seed, -3, 5);
    CHECK(v >= -3 && v <= 5);
  }
  int32_t s = 3;
  CHECK_EQ(dist::uniform(s, 9, 2), 9);  // start >= end: start, and the seed is untouched
  CHECK_EQ(s, 3);
  bool ok = true;
  CHECK_EQ(dist::exponential(s, 0, ok), 0);
  CHECK(!ok);
  CHECK_EQ(dist::poisson(s, -1, ok), 0);
  CHECK(!ok);
  CHECK_EQ(dist::chiSquare(s, 0, ok), 0);
  CHECK(!ok);
  CHECK_EQ(dist::t(s, 0, ok), 0);
  CHECK(!ok);
  CHECK_EQ(dist::erlang(s, 0, 5, ok), 0);
  CHECK(!ok);
  CHECK_EQ(s, 3);
  for (int i = 0; i < 200; ++i) {
    CHECK(dist::poisson(s, 4, ok) >= 0);
    CHECK(ok);
    CHECK(dist::exponential(s, 10, ok) >= 0);
  }
}
