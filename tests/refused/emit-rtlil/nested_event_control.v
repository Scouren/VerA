// --emit-rtlil: a nested event or delay control.
//! inherited IEEE 1364-2005 9.7
//! reject E1264
module m(input clk, output reg q);
  always @(posedge clk) begin @(posedge clk); q <= ~q; end
endmodule
