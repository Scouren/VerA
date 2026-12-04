// --emit-rtlil: a jump statement --emit-rtlil does not lower.
//! lrm A.6.5
//! reject E1267
module m(input clk, output reg q);
  always @(posedge clk) begin q <= ~q; return; end
endmodule
