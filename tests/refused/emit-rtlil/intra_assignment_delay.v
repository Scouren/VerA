// --emit-rtlil: an intra-assignment delay or event control.
//! inherited IEEE 1364-2005 9.7.7
//! reject E1260
module m(input clk, output reg q);
  always @(posedge clk) q <= #1 ~q;
endmodule
