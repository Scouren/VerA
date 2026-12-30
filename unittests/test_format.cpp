// The display formatter (sim/format.h): every rule with the clause it comes from.
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

#include "helpers.h"
#include "vams/sim/format.h"
#include "vams/sim/runner.h"

using namespace vams;

namespace {
std::string display(std::vector<FormatArg> args, FormatOptions o = {}) {
  std::string out;
  formatDisplay(args, o, out);
  return out;
}
std::string sformat(std::string_view fmt, std::vector<FormatArg> args, std::vector<FormatIssue>* issues = nullptr) {
  std::string out;
  formatString(fmt, args, FormatOptions{}, out, issues);
  return out;
}
FormatArg lit(std::string_view s) {
  return FormatArg::string(s, true);
}
}  // namespace

TEST(format_decimal_field_is_sized_by_the_operand) {
  // 1364 17.1.1.3: the widest value of the type, leading zeros replaced by spaces.
  // 32 bits signed: 11 columns
  CHECK_EQ(sformat("[%d]", {FormatArg::integer(5)}), std::string("[          5]"));
  CHECK_EQ(sformat("[%d]", {FormatArg::integer(-42)}), std::string("[        -42]"));
  CHECK_EQ(sformat("[%d]", {FormatArg::integer(7, 12, false)}), std::string("[   7]"));  // 12 bits: 4095
  CHECK_EQ(sformat("[%d]", {FormatArg::integer(0, 1, true)}), std::string("[ 0]"));      // 1 bit signed: -1
  CHECK_EQ(sformat("[%d]", {FormatArg::integer(1, 1, false)}), std::string("[1]"));      // a comparison
  CHECK_EQ(sformat("[%0d]", {FormatArg::integer(10, 12, false)}), std::string("[10]"));  // %0d overrides the sizing
}

TEST(format_integer_conversions_take_c_flags) {
  // LRM 9.4.3: the integer conversions share the C prefix of the real ones.
  CHECK_EQ(sformat("%05d", {FormatArg::integer(-42)}), std::string("-0042"));
  CHECK_EQ(sformat("%+05d", {FormatArg::integer(7)}), std::string("+0007"));
  CHECK_EQ(sformat("%+d", {FormatArg::integer(42)}), std::string("+42"));
  CHECK_EQ(sformat("% d", {FormatArg::integer(42)}), std::string(" 42"));
  CHECK_EQ(sformat("%5d", {FormatArg::integer(-42)}), std::string("  -42"));
  CHECK_EQ(sformat("%-5d|", {FormatArg::integer(42)}), std::string("42   |"));
  CHECK_EQ(sformat("%4097d", {FormatArg::integer(1)}), std::string(4096, ' ') + "1");
}

TEST(format_other_radices_show_the_bit_pattern) {
  // 1364 17.1.1.2, 17.1.1.3: sized by the operand, leading zeros shown, %0h the minimum.
  CHECK_EQ(sformat("%h", {FormatArg::integer(-42)}), std::string("ffffffd6"));
  CHECK_EQ(sformat("%h", {FormatArg::integer(255)}), std::string("000000ff"));
  CHECK_EQ(sformat("%0h", {FormatArg::integer(255)}), std::string("ff"));
  CHECK_EQ(sformat("%H", {FormatArg::integer(255)}), std::string("000000FF"));
  CHECK_EQ(sformat("%o", {FormatArg::integer(-5)}), std::string("37777777773"));
  CHECK_EQ(sformat("%b", {FormatArg::integer(-5)}), std::string("11111111111111111111111111111011"));
  CHECK_EQ(sformat("%h", {FormatArg::integer(10, 12, false)}), std::string("00a"));
  CHECK_EQ(sformat("%x", {FormatArg::integer(4096)}), std::string("00001000"));  // %x is %h
}

TEST(format_real_conversions_are_c_printf) {
  CHECK_EQ(sformat("%e", {FormatArg::real(1.5)}), std::string("1.500000e+00"));
  CHECK_EQ(sformat("%10.4e", {FormatArg::real(0.0625)}), std::string("6.2500e-02"));
  CHECK_EQ(sformat("%12.4e", {FormatArg::real(0.5)}), std::string("  5.0000e-01"));
  CHECK_EQ(sformat("%7.2f", {FormatArg::real(-0.5)}), std::string("  -0.50"));
  CHECK_EQ(sformat("%g", {FormatArg::real(0.00025)}), std::string("0.00025"));
  CHECK_EQ(sformat("%.5000f", {FormatArg::real(0.5)}), "0.5" + std::string(4999, '0'));
  CHECK_EQ(sformat("%g", {FormatArg::integer(3)}), std::string("3"));  // an integer under a real conversion
}

// The interpreter and a compiled program make a NaN with different signs.
TEST(format_a_nan_has_no_sign) {
  for (const double nan : {std::numeric_limits<double>::quiet_NaN(), -std::numeric_limits<double>::quiet_NaN()}) {
    CHECK_EQ(sformat("%g %E %5.1f %r", std::vector(4, FormatArg::real(nan))), std::string("nan NAN   nan nan"));
    CHECK_EQ(display({FormatArg::real(nan)}), std::string("nan"));
  }
}

TEST(format_engineering_notation_uses_scale_factors) {
  // LRM 9.4.3 table 9-23 (%r) with the symbols of LRM 2.6.2.
  CHECK_EQ(sformat("%r", {FormatArg::real(0.0015)}), std::string("1.5m"));
  CHECK_EQ(sformat("%r", {FormatArg::real(1.5e6)}), std::string("1.5M"));
  CHECK_EQ(sformat("%R", {FormatArg::real(2.0e-13)}), std::string("200f"));
  CHECK_EQ(sformat("%r", {FormatArg::real(1e-9)}), std::string("1n"));
  CHECK_EQ(sformat("%r", {FormatArg::real(4.0)}), std::string("4"));
  CHECK_EQ(sformat("%r", {FormatArg::real(0.0)}), std::string("0"));
  CHECK_EQ(sformat("%r", {FormatArg::real(-3e-9)}), std::string("-3n"));
  // A precision is that of %g, and never writes an exponent beside the scale factor; a width pads.
  CHECK_EQ(sformat("%.3r", {FormatArg::real(1234.5)}), std::string("1.23K"));
  CHECK_EQ(sformat("%10.4r|", {FormatArg::real(1.23456e-9)}), std::string("    1.235n|"));
  CHECK_EQ(sformat("%.2r", {FormatArg::real(470e6)}), std::string("470M"));
  CHECK_EQ(sformat("%.3r", {FormatArg::real(999.9e3)}), std::string("1M"));
  CHECK_EQ(sformat("%r", {FormatArg::real(0.9999999999)}), std::string("1"));
  CHECK_EQ(sformat("%.3r", {FormatArg::real(999.9e12)}), std::string("1e+03T"));  // there is no larger one
}

TEST(format_conversions_without_an_argument) {
  // LRM 9.4.3: %m, %l and %% take no argument, so the conversions around them keep theirs.
  FormatOptions o;
  o.hierName = "top.x1";
  o.libraryCell = "work.cell";
  std::string out;
  std::vector<FormatArg> args{FormatArg::integer(42), FormatArg::integer(7)};
  formatString("%0d %l %m %0d 100%%", args, o, out);
  CHECK_EQ(out, std::string("42 work.cell top.x1 7 100%"));
}

TEST(format_strings_and_characters) {
  CHECK_EQ(sformat("%s|%6s|%-6s|", {FormatArg::string("ab"), FormatArg::string("ab"), FormatArg::string("ab")}),
           std::string("ab|    ab|ab    |"));
  CHECK_EQ(sformat("%c", {FormatArg::integer(65)}), std::string("A"));
  // an integral value as characters (1364 3.6)
  CHECK_EQ(sformat("%s", {FormatArg::integer(0x41424344)}), std::string("ABCD"));
}

TEST(format_display_argument_runs) {
  // LRM 9.4.1: every string literal no conversion consumed starts a new format run; a
  // string a conversion consumed is an operand; a null argument is one space; an
  // argument without a conversion is printed in its default format.
  CHECK_EQ(display({lit("a=%0d"), FormatArg::integer(1), lit("b=%0d"), FormatArg::integer(2)}), std::string("a=1b=2"));
  CHECK_EQ(display({lit("%s;"), lit("x"), lit("end=%0d"), FormatArg::integer(9)}), std::string("x;end=9"));
  CHECK_EQ(display({lit("null=["), FormatArg::null(), lit("] bare="), FormatArg::integer(7)}),
           std::string("null=[ ] bare=          7"));
  // a string variable is not a format
  CHECK_EQ(display({FormatArg::real(0.5), FormatArg::string("v")}), std::string("0.5v"));
  FormatOptions hex;
  hex.radix = 'h';
  CHECK_EQ(display({FormatArg::integer(255)}, hex), std::string("000000ff"));  // $displayh
}

TEST(format_reports_mismatches_and_continues) {
  // LRM 9.5.3: too few or too many arguments is a warning, and execution continues.
  std::vector<FormatIssue> issues;
  CHECK_EQ(sformat("<%0d>", {FormatArg::integer(7), FormatArg::integer(9)}, &issues), std::string("<7>"));
  CHECK_EQ(issues.size(), size_t(1));
  CHECK(issues[0].kind == FormatIssue::ExtraArgument);
  issues.clear();
  CHECK_EQ(sformat("%0d %0d", {FormatArg::integer(7)}, &issues), std::string("7 "));
  CHECK_EQ(issues.size(), size_t(1));
  CHECK(issues[0].kind == FormatIssue::MissingArgument);
}

TEST(format_parse_reports_every_specification) {
  std::vector<FormatSpec> specs = parseFormat("a %5.2f b %% c %-08d %m %q");
  CHECK_EQ(specs.size(), size_t(5));
  CHECK(specs[0].conversion == 'f' && specs[0].hasWidth && specs[0].width == 5 && specs[0].hasPrecision &&
        specs[0].precision == 2 && specs[0].consumes());
  CHECK(specs[1].conversion == '%' && !specs[1].consumes());
  CHECK(specs[2].conversion == 'd' && specs[2].minus && specs[2].zero && specs[2].width == 8);
  CHECK(specs[3].conversion == 'm' && !specs[3].consumes());
  CHECK(specs[4].conversion == 0);
}

TEST(format_unescape_string_literal) {
  // LRM 2.7 / 1364 3.6.2.
  CHECK_EQ(unescapeString("a\\tb\\n\\\\\\\"\\101\\x41"), std::string("a\tb\n\\\"AA"));
}

TEST(scan_reads_items_as_the_format_says) {
  // LRM 9.5.4.2 / IEEE 1364-2005 17.2.4.3: white space in the format skips any white
  // space, a conversion reads one item, anything else must match.
  size_t used = 0;
  std::vector<ScanItem> items = scanFormat("  42 -7 2.5e3 volts!", "%d %d %g %s", &used);
  CHECK_EQ(items.size(), size_t{4});
  CHECK(items[0].kind == ScanItem::Integer);
  CHECK_EQ(items[0].i, int64_t{42});
  CHECK_EQ(items[1].i, int64_t{-7});
  CHECK(items[2].kind == ScanItem::Real);
  CHECK_EQ(items[2].r, 2500.0);
  CHECK(items[3].kind == ScanItem::String);
  CHECK_EQ(items[3].s, std::string("volts!"));
  CHECK_EQ(used, size_t{20});
}

TEST(scan_radices_and_literal_text) {
  std::vector<ScanItem> items = scanFormat("x=ff y=17 z=101", "x=%h y=%o z=%b");
  CHECK_EQ(items.size(), size_t{3});
  CHECK_EQ(items[0].i, int64_t{255});
  CHECK_EQ(items[1].i, int64_t{15});
  CHECK_EQ(items[2].i, int64_t{5});
}

TEST(scan_stops_at_the_first_mismatch) {
  size_t used = 0;
  std::vector<ScanItem> items = scanFormat("12 oops 3", "%d %d %d", &used);
  CHECK_EQ(items.size(), size_t{1});
  CHECK_EQ(items[0].i, int64_t{12});
  items = scanFormat("a=1", "b=%d");
  CHECK_EQ(items.size(), size_t{0});
  items = scanFormat("", "%d");
  CHECK_EQ(items.size(), size_t{0});
}

TEST(scan_skips_a_suppressed_item_and_reads_characters) {
  std::vector<ScanItem> items = scanFormat("1 2 Q", "%*d %d %c");
  CHECK_EQ(items.size(), size_t{2});
  CHECK_EQ(items[0].i, int64_t{2});
  CHECK_EQ(items[1].i, int64_t{'Q'});
}

TEST(scan_reads_engineering_notation) {
  std::vector<ScanItem> items = scanFormat("1.5k 2m", "%r %r");
  CHECK_EQ(items.size(), size_t{2});
  CHECK_EQ(items[0].r, 1500.0);
  CHECK_EQ(items[1].r, 2e-3);
}

// A transcript's numbers are "%.6e" with a short exponent.
TEST(sci_is_printf_with_a_short_exponent) {
  CHECK_EQ(sci(0.0), std::string("0.000000e0"));
  CHECK_EQ(sci(-1.5e-7), std::string("-1.500000e-7"));
  CHECK_EQ(sci(2.5e123), std::string("2.500000e123"));
  uint64_t bits = 88172645463325252ull;
  int differ = 0;
  for (int k = 0; k < 20000; ++k) {
    bits ^= bits << 13, bits ^= bits >> 7, bits ^= bits << 17;
    const double v = k % 2 ? std::bit_cast<double>(bits) : (10000005 + 10.0 * k) / (1 << k % 20);  // ties, too
    if (!std::isfinite(v)) continue;
    char text[64];
    std::snprintf(text, sizeof text, "%.6e", v);
    const std::string s(text);
    const size_t e = s.find('e');
    differ += sci(v) != s.substr(0, e + 1) + std::to_string(std::atoi(s.c_str() + e + 1));
  }
  CHECK_EQ(differ, 0);
}
