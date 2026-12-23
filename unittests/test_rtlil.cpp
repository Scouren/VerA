// `--emit=rtlil` (src/rtlil/). What the text means is checked elsewhere: tests/rtlil/ pins
// whole outputs, tools/rtlil_check.py reads them back and simulates them beside `--run`,
// tools/rtlil_yosys.py has Yosys synthesise and prove them. Here: the netlist builder's
// folding, and behaviour at the edges (sharing, names, deep nesting, all or nothing).
#include <filesystem>
#include <format>
#include <fstream>

#include "../src/rtlil/net.h"
#include "helpers.h"
#include "vams/backend/rtlil.h"

using namespace vams;
using rtlil::Net;
using rtlil::Op;
using rtlil::Sig;

namespace {
struct Result {
  int status = 0;
  std::string out, err;
};
Result emit(const std::string& text, std::vector<std::string> args = {}) {
  args.push_back("--emit=rtlil");
  args.push_back("test.v");
  auto options = parseArgs(args, "vamsc");
  options->hasSourceText = true;
  options->sourceText = text;
  Result r;
  r.status = emitRtlil(*options, r.out, r.err, false);
  return r;
}
size_t count(const std::string& text, std::string_view what) {
  size_t n = 0;
  for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++n;
  return n;
}
std::string bitsOf(Net& n, Sig s) {   // most significant first; a letter for a wire's bit
  std::string t;
  for (uint32_t i = s.width; i-- > 0;) t += n.bitAt(s, i) ? n.bitAt(s, i) : 'w';
  return t;
}
}  // namespace

TEST(rtlil_net_folds_constants_and_shares_cells) {
  Net n;
  n.clear();
  const Sig a = n.whole(n.addWire(8)), b = n.whole(n.addWire(8)), s = n.whole(n.addWire(1));
  CHECK(n.same(n.arith(Op::Add, a, b, false), n.arith(Op::Add, a, b, false)));
  CHECK_EQ(n.cells.size(), size_t(1));
  CHECK_EQ(bitsOf(n, n.arith(Op::Add, n.number(8, 200), n.number(8, 100), false)), "00101100");
  CHECK_EQ(bitsOf(n, n.arith(Op::Mul, a, n.number(8, 8), false)), "wwwww000");      // wires only
  CHECK_EQ(bitsOf(n, n.bitwise(Op::And, a, n.number(8, 0x3c))), "00wwww00");
  CHECK_EQ(bitsOf(n, n.arith(Op::Div, a, n.number(8, 0), false)), "xxxxxxxx");
  CHECK_EQ(n.cells.size(), size_t(1));
  CHECK(n.same(n.mux(s, a, a), a));
  CHECK(n.same(n.mux(s, n.filled(8, 'x'), b), b));                                  // x is any value
  CHECK(n.same(n.compare(Op::Eq, s, n.number(1, 1), false), s));
  CHECK_EQ(bitsOf(n, n.compare(Op::Lt, n.extend(a, 12, false), n.number(12, 256), false)), "1");
  // Bits that both sides share do not reach the multiplexer.
  const Sig m = n.mux(s, a, n.replace(a, 2, n.slice(b, 0, 3)));
  CHECK_EQ(m.n, uint32_t(3));
  CHECK_EQ(n.wires[n.of(m)[1].wire].width, uint32_t(3));
}

TEST(rtlil_net_finds_enables_and_cofactors) {
  Net n;
  n.clear();
  const uint32_t q = n.addWire(4), sw = n.addWire(1);
  const Sig home = n.whole(q), d = n.whole(n.addWire(4)), s = n.whole(sw), t = n.whole(n.addWire(1));
  // if (s) q = d; else if (t) q[1:0] = 3;
  const Sig inner = n.mux(t, home, n.replace(home, 0, n.number(2, 3)));
  const Sig v = n.mux(s, inner, d);
  const auto parts = n.parts(v, Net::Hole{Net::Hole::Home, q, 1, 4});
  CHECK_EQ(parts.size(), size_t(2));
  CHECK(parts[0].width == 2 && parts[1].width == 2);
  CHECK(n.same(parts[1].en, s) && n.same(parts[1].d, n.slice(d, 2, 2)));            // the high half: only when s
  Net::Cofactor one{sw, 0, '1', {}}, zero{sw, 0, '0', {}};
  CHECK(n.same(n.cofactor(v, one), d));
  CHECK(n.same(n.cofactor(v, zero), inner));
}

TEST(rtlil_writes_one_module_per_parameter_set) {
  const char* child = "module c #(parameter W = 4, parameter [79:0] LONG = 1)(input [W-1:0] a, output [W-1:0] y); assign y = ~a; endmodule\n";
  Result r = emit(std::string(child) + "module top(input [7:0] a, output [7:0] x, y, z, u);\n"
                                       "  c #(.W(8)) c0(a, x), c1(a, y);\n  c c2(a[3:0], z[3:0]);\n  c #(.LONG(80'h123)) c3(a[3:0], u[3:0]);\nendmodule\n");
  CHECK_EQ(r.status, 0);
  CHECK_EQ(count(r.out, "\nmodule "), size_t(4));
  CHECK_EQ(count(r.out, "cell $paramod\\c\\W=s32'00000000000000000000000000001000 \\c"), size_t(2));
  CHECK_EQ(count(r.out, "attribute \\hdlname \"\\\\c\"\n"), size_t(2));
  CHECK(r.out.find("module \\c\n") != std::string::npos);
  CHECK(r.out.find("module $paramod$") != std::string::npos);                       // a digest: the values are long
  CHECK_EQ(count(r.out, "attribute \\top 1\n"), size_t(1));
}

TEST(rtlil_writes_all_or_nothing) {
  const std::string good = "module a(input x, output y); assign y = x; endmodule\n", bad = "module b(input x, output reg y); always @(posedge x) #1 y = 1; endmodule\n";
  Result r = emit(good + bad);
  CHECK_EQ(r.status, 1);
  CHECK(r.out.empty());
  CHECK(r.err.find("VA1600") != std::string::npos);
  const std::string path = (std::filesystem::temp_directory_path() / "vamsc_rtlil_test.il").string();
  std::filesystem::remove(path);
  CHECK_EQ(emit(bad, {"-o", path}).status, 1);
  CHECK(!std::filesystem::exists(path));
  CHECK_EQ(emit(good + bad, {"--top=a", "-o", path}).status, 0);                    // only what the top module needs
  std::ifstream file(path);
  std::string first;
  std::getline(file, first);
  CHECK_EQ(first, "# Generated by vamsc --emit=rtlil");
  std::filesystem::remove(path);
}

TEST(rtlil_warnings_can_be_silenced_or_made_errors) {
  const std::string text = "module a(input c, x, output reg y); always @(posedge c) y <= #1 x; endmodule\n";
  CHECK(emit(text).err.find("VA1601") != std::string::npos);
  CHECK(emit(text, {"-Wno-synth-ignored"}).err.empty());
  Result r = emit(text, {"-Werror=synth-ignored"});
  CHECK(r.status == 1 && r.out.empty());
}

TEST(rtlil_takes_deep_and_wide_statements) {
  std::string chain = "module m(input [11:0] s, input c, output reg [11:0] y, output reg [2047:0] w);\n  always @* begin\n    ";
  for (int i = 0; i < 3000; ++i) chain += std::format("if (s == {}) y = {}; else\n    ", i, (i * 7) % 4096);
  chain += "y = 0;\n  end\n  always @(posedge c) w[s] <= 1;\nendmodule\n";
  Result r = emit(chain);
  CHECK_EQ(r.status, 0);
  CHECK_EQ(count(r.out, "cell $eq "), size_t(3000));
  CHECK_EQ(count(r.out, "cell $dff"), size_t(1));                                   // one register of 2048 bits, a shifted mask
}
