#include "sources.h"

namespace vams::bench {
namespace {
const std::string kDisciplines = "`include \"disciplines.vams\"\n";
const std::string kCell =
    "module rcd(a, b);\n  inout a, b; electrical a, b;\n  parameter real r = 1k, is = 1e-14, c = 1p;\n"
    "  analog begin\n    I(a, b) <+ V(a, b) / r;\n    I(b) <+ is * (exp(V(b) / $vt) - 1.0) + ddt(c * V(b));\n  "
    "end\nendmodule\n";

std::string num(size_t i) {
  return std::to_string(i);
}
}  // namespace

// A source of roughly `lines` lines: many small compact models exercising parameters,
// variables, conditionals, math built-ins, ddt and contributions.
std::string modelsSource(size_t lines) {
  std::string s =
      "nature Current; units = \"A\"; access = I; abstol = 1e-12; endnature\n"
      "nature Voltage; units = \"V\"; access = V; abstol = 1e-6; endnature\n"
      "discipline electrical; potential Voltage; flow Current; enddiscipline\n";
  size_t count = 3;
  for (size_t m = 0; count < lines; ++m) {
    std::string id = std::to_string(m);
    s += "module dev" + id +
         "(a, b, c);\n"
         "  inout a, b, c;\n"
         "  electrical a, b, c;\n"
         "  parameter real r" +
         id + " = " + std::to_string(1 + m % 97) +
         "k from (0:inf);\n"
         "  parameter real is = 1e-14 from (0:inf);\n"
         "  parameter real cap = " +
         std::to_string(1 + m % 13) +
         "p from [0:inf);\n"
         "  real vd, id, q;\n"
         "  analog begin\n"
         "    vd = V(a, b) - V(c) * 0.5;\n"
         "    id = is * (exp(vd / $vt) - 1.0) + vd / r" +
         id +
         ";\n"
         "    if (vd > 0.3)\n"
         "      id = id + 1e-3 * tanh(vd - 0.3) * sqrt(vd + 1.0);\n"
         "    else\n"
         "      id = id - 1e-6 * vd * vd;\n"
         "    q = cap * V(a, b) * (1.0 + 0.1 * V(a, b));\n"
         "    I(a, b) <+ id;\n"
         "    I(a, b) <+ ddt(q);\n"
         "    I(c) <+ V(c) / (r" +
         id +
         " * 10.0) + min(vd, 2.0) * 1e-9;\n"
         "  end\n"
         "endmodule\n";
    count += 20;
  }
  return s;
}

// The sources the back end's measurements use (docs/notes/backend-perf.md), printed by
// `--source`: an RC-diode ladder of N cells (one module flattened from N instances), and
// N instances of a 32-bit LFSR on one clock for C cycles (the digital kernel).
std::string ladderSource(size_t n) {
  std::string s = kDisciplines + kCell + "module top(in, out);\n  inout in, out; electrical in, out;\n";
  if (n > 1) {
    s += "  electrical ";
    for (size_t i = 1; i < n; ++i) s += (i > 1 ? ", n" : "n") + std::to_string(i);
    s += ";\n";
  }
  auto node = [&](size_t i) {
    return i == 0 ? std::string("in") : i == n ? std::string("out") : "n" + std::to_string(i);
  };
  for (size_t i = 0; i < n; ++i)
    s += "  rcd #(.r(" + std::to_string(1000 + i) + ")) c" + std::to_string(i) + "(" + node(i) + ", " + node(i + 1) +
         ");\n";
  return s + "endmodule\n";
}
std::string lfsrSource(size_t n, size_t cycles) {
  return "module lfsr(input clk, input [31:0] seed, output [31:0] q);\n  reg [31:0] r;\n  initial r = seed;\n"
         "  always @(posedge clk) r <= {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]};\n  assign q = r;\nendmodule\n"
         "module top;\n  parameter N = " +
         std::to_string(n) + ", C = " + std::to_string(cycles) +
         ";\n  reg clk = 0;\n  wire [31:0] q [0:N-1];\n  genvar i;\n"
         "  generate for (i = 0; i < N; i = i + 1) begin : g\n    lfsr u(.clk(clk), .seed(32'h1234567 + i), "
         ".q(q[i]));\n  end endgenerate\n"
         "  integer k; reg [31:0] acc;\n  initial begin\n    repeat (C) begin #5 clk = 1; #5 clk = 0; end\n    acc = "
         "0;\n"
         "    for (k = 0; k < N; k = k + 1) acc = acc ^ q[k];\n    $display(\"%h\", acc);\n    $finish;\n  "
         "end\nendmodule\n";
}

std::string scaleSource(const std::string& shape, size_t n) {
  std::string s = kDisciplines + "module r(a, b);\n  inout a, b; electrical a, b;\n  parameter real g = 1m;\n";
  if (shape == "conditions")
    s += "  real x, y, q;\n  analog begin\n    x = V(a, b);\n    if (x > 1) x = 1;\n    if (x < 0) y = x; else y = g * "
         "x;\n    q = ddt(1p * y);\n    I(a, b) <+ y + q * q;\n  end\nendmodule\n";
  else if (shape == "sources")
    s += "  electrical m;\n  analog begin V(a, m) <+ 0; I(m, b) <+ g * V(m, b) + white_noise(1e-20 * g, \"r\"); "
         "end\nendmodule\n";
  else
    s += "  analog I(a, b) <+ g * V(a, b);\nendmodule\n";
  const std::string last = num(n), end = num(n - 1);
  if (shape == "tops") {
    for (size_t i = 0; i < n; ++i)
      s += "module t" + num(i) + "(p);\n  inout p; electrical p, q;\n  r u(p, q);\n  r w(q, p);\nendmodule\n";
    return s;
  }
  s += "module top(p);\n  inout p; electrical p;\n  electrical [0:" + last + "] n;\n";
  if (shape == "array") return s + "  r u[0:" + end + "](n[0:" + end + "], n[1:" + last + "]);\nendmodule\n";
  for (size_t i = 0; i < n; ++i) s += "  r u" + num(i) + "(n[" + num(i) + "], n[" + num(i + 1) + "]);\n";
  return s + "endmodule\n";
}
std::string generateSource(size_t steps) {
  return kDisciplines + kCell +
         "module top(a, z);\n  inout a, z; electrical a, z;\n  parameter integer N = " + num(steps) +
         ";\n  electrical [0:N] n;\n  genvar i;\n  generate for (i = 0; i < N; i = i + 1) begin : g\n    electrical "
         "m;\n"
         "    if (i % 2) begin : odd\n      rcd #(.r(1000 + i)) u(n[i], m);\n    end else begin : even\n      rcd "
         "#(.r(2000 + i)) u(n[i], m);\n    end\n"
         "    rcd v(m, n[i + 1]);\n  end endgenerate\n  analog begin V(a, n[0]) <+ 0; V(n[N], z) <+ 0; "
         "end\nendmodule\n";
}

std::string treeSource(size_t fan, size_t depth) {
  std::string s = kDisciplines + kCell, below = "rcd";
  for (size_t d = 0; d < depth; ++d) {
    s += "module h" + num(d) + "(a, b);\n  inout a, b; electrical a, b;\n  parameter real r = 1k;\n";
    for (size_t i = 1; i < fan; ++i) s += "  electrical n" + num(i) + ";\n";
    for (size_t i = 0; i < fan; ++i)
      s += "  " + below + " #(.r(r + " + num(i) + ")) u" + num(i) + "(" + (i == 0 ? "a" : "n" + num(i)) + ", " +
           (i + 1 == fan ? "b" : "n" + num(i + 1)) + ");\n";
    s += "endmodule\n";
    below = "h" + num(d);
  }
  return s;
}

std::string spiceSource(size_t cells) {
  std::string s =
      "//! spice .MODEL DM D IS=1E-14\n//! spice .SUBCKT CELL A B\n//! spice R1 A M 1K\n//! spice C1 M B 1P\n//! spice "
      "D1 M B DM\n//! spice .ENDS CELL\n"
      "//! spice .SUBCKT NET N0 N" +
      num(cells) + "\n";
  for (size_t i = 0; i < cells; ++i) s += "//! spice X" + num(i) + " N" + num(i) + " N" + num(i + 1) + " CELL\n";
  return s + "//! spice .ENDS NET\n" + kDisciplines +
         "module top(a, b);\n  inout a, b; electrical a, b;\n  net x1(a, b);\nendmodule\n";
}

std::string wideSource(size_t n) {
  std::string s = kDisciplines + "module wide(a, b);\n  inout a, b; electrical a, b;\n";
  for (size_t i = 0; i < n; ++i) s += "  parameter real p" + num(i) + " = " + num(i) + ".5;\n  real v" + num(i) + ";\n";
  s += "  analog begin\n";
  for (size_t i = 0; i < n; ++i) {
    std::string v = "v" + num(i);
    s += "    " + v + " = p" + num(i) + " * V(a, b) + " + (i ? "v" + num(i - 1) : "0") + ";\n    if (" + v + " > " +
         num(i) + ".25) " + v + " = " + v + " * 2;\n";
  }
  return s + "    I(a, b) <+ v" + num(n - 1) + ";\n  end\nendmodule\n";
}

std::string mixedSource(size_t pairs) {
  std::string s = "//! print none\n//! analysis tran\n//! time 0, 10n\n`timescale 1ns/1ns\n" + kDisciplines +
                  "module inv(input wire a, output reg y);\n  initial y = 0;\n  always @(a) #1 y = ~a;\nendmodule\n"
                  "module load(p);\n  inout p; electrical p; real v;\n  analog begin v = V(p); I(p) <+ v / 1k + ddt(1p "
                  "* v); end\nendmodule\n"
                  "connectmodule d2a(d, a);\n  input d; output a; logic d; electrical a;\n  analog V(a) <+ "
                  "transition(d ? 1.0 : 0.0, 0, 1n);\nendmodule\n"
                  "connectrules r; connect d2a; endconnectrules\nmodule top;\n  reg clk; initial begin clk = 0; repeat "
                  "(4) #5 clk = ~clk; end\n";
  for (size_t i = 0; i < pairs; ++i)
    s += "  inv i" + num(i) + "(.a(clk), .y(w" + num(i) + "));\n  load l" + num(i) + "(w" + num(i) + ");\n";
  return s + "endmodule\n";
}

std::string runSource(size_t points) {
  std::string s = "//! analysis tran\n//! print none\n//! bias V(in) = 1.0, V(gnd) = 0.0\n//! solve\n//! time ";
  for (size_t i = 0; i < points; ++i) s += (i ? ", " : "") + num(i) + "n";
  return s + "\n" + kDisciplines +
         "module filter(in, gnd);\n  inout in, gnd; electrical in, gnd, x, y, z;\n  parameter real r = 1k, c = 1p, is "
         "= 1e-14;\n  real vd, q; integer k;\n"
         "  analog begin\n    I(in, x) <+ V(in, x) / r;\n    I(x, gnd) <+ ddt(c * V(x, gnd));\n    I(x, y) <+ V(x, y) "
         "/ (2 * r);\n"
         "    vd = V(y, gnd);\n    q = 0;\n    for (k = 0; k < 8; k = k + 1) q = q + c * vd / (k + 1);\n"
         "    if (vd > 0.3) I(y, gnd) <+ is * (limexp(vd / $vt) - 1.0);\n    else I(y, gnd) <+ is * vd / $vt;\n"
         "    I(y, gnd) <+ ddt(q);\n    V(z, gnd) <+ laplace_nd(vd, '{1}, '{1, 1n});\n    I(in, gnd) <+ slew(vd, 1e9, "
         "-1e9) * 1u;\n  end\nendmodule\n";
}

std::string stagesSource(size_t n) {
  std::string s =
      "module stage(input clk, input [7:0] d, output reg [7:0] q);\n  initial q = 0;\n  always @(posedge clk) q <= d + "
      "1;\nendmodule\n"
      "module top;\n  reg clk = 0;\n  wire [7:0] w0 = 8'd0;\n";
  for (size_t i = 0; i < n; ++i)
    s += "  wire [7:0] w" + num(i + 1) + ";\n  stage c" + num(i) + "(clk, w" + num(i) + ", w" + num(i + 1) + ");\n";
  return s + "  initial begin repeat (2) begin #5 clk = 1; #5 clk = 0; end $display(\"%d\", w" + num(n) +
         "); $finish; end\nendmodule\n";
}

}  // namespace vams::bench
