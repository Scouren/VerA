// --emit-rtlil: a fork-join block --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.8.2
//! reject E1256
module m(input clk, output reg q);
  always @(posedge clk) fork q <= ~q; join
endmodule
