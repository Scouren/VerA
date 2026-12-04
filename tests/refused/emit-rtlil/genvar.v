// --emit-rtlil: a generate construct --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.4
//! reject E1204
module m(input clk, output reg q);
  genvar i;
  always @(posedge clk) q <= ~q;
endmodule
