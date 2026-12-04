// --emit-rtlil: an analog contribution --emit-rtlil does not lower.
//! lrm 5.6
//! reject E1268
module m(input clk, output reg q);
  always @(posedge clk) V(q) <+ 1.0;
endmodule
