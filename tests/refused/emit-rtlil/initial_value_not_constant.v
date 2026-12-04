// --emit-rtlil: an initial value --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1254
module m(input clk, input a, output reg q);
  initial q = a;
  always @(posedge clk) q <= ~q;
endmodule
