// --emit-rtlil: a named event --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.7.3
//! reject E1208
module m(input clk, output reg q);
  event ev;
  always @(posedge clk) q <= ~q;
endmodule
