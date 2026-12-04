// --emit-rtlil: an initial assignment with a delay or event control.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1252
module m(input clk, output reg q);
  initial q = #1 1'b0;
  always @(posedge clk) q <= ~q;
endmodule
