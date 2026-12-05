// --emit-rtlil: a function --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.4
//! reject E1207
module m(input clk, output reg q);
  analog function real f;
    input x;
    real x;
    f = x;
  endfunction
  always @(posedge clk) q <= ~q;
endmodule
