// --emit-rtlil: an initial block that is not constant assignments.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1251
module m(input clk, output reg q);
  initial $display("x");
  always @(posedge clk) q <= ~q;
endmodule
