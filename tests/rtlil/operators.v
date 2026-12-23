//@ args: --emit=rtlil
// cosim: clean
// Every operator, with operands of different sizes and signs: the size of each cell is that
// of the context (IEEE 1364-2005 5.4), its operands keep the sizes they have.
module operators(input [7:0] a, input [3:0] b, input signed [7:0] sa, input signed [3:0] sb, input c,
                 output [8:0] add, output [7:0] sub, output [11:0] mul, output signed [11:0] smul, output [7:0] div, mod, sdiv, smod,
                 output [7:0] band, bor, bxor, bxnor, bnot, neg, output signed [11:0] wide,
                 output [5:0] red, output [7:0] shl, shr, sshr, ashr, output [9:0] cmp, output [3:0] scmp,
                 output land, lor, lnot, output [7:0] cond, sq, output [15:0] pow, output [11:0] cat, output [7:0] by4, over4, mod4);
  assign add = a + b;
  assign sub = a - b;
  assign mul = a * b;
  assign smul = sa * sb;
  assign div = a / (b | 4'd1);
  assign mod = a % (b | 4'd1);
  assign sdiv = sa / (sb | 4'sd1);
  assign smod = sa % (sb | 4'sd1);
  assign band = a & b, bor = a | b, bxor = a ^ sa, bxnor = a ~^ sa, bnot = ~b, neg = -b;
  assign wide = sa + sb;                              // signed: both extended by their sign
  assign red = {&a, ~&a, |a, ~|a, ^a, ~^a};
  assign shl = a << b, shr = sa >> b, sshr = sa >>> b, ashr = a >>> b;
  assign cmp = {a < sa, a <= b, a > b, a >= b, a == sa, a != b, a === sa, a !== b, a == 0, b == 4'd9};
  assign scmp = {sa < sb, sa <= sb, sa > sb, sa >= sb};   // signed, because both operands are
  assign land = a && b, lor = a || c, lnot = !a;
  assign cond = c ? sa : sb;
  assign sq = b ** 2;
  assign pow = 2 ** b;
  assign cat = {{2{c, 1'b0}}, a};
  assign by4 = a * 4, over4 = a / 4, mod4 = a % 4;    // wires only
endmodule
