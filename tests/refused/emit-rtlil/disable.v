// --emit-rtlil: a disable statement --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.3
//! reject E1266
module m(input clk, output reg q);
  always @(posedge clk) begin : b q <= ~q; disable b; end
endmodule
