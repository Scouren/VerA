// --emit-rtlil: an analog block --emit-rtlil does not lower.
//! lrm 5.2
//! reject E1202
module m(input clk, output reg q);
  analog begin end
  always @(posedge clk) q <= ~q;
endmodule
