// --emit-rtlil: an event trigger --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.7.3
//! reject E1265
module m(input clk, output reg q);
  always @(posedge clk) begin -> ev; q <= ~q; end
endmodule
