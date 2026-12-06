// --emit-rtlil: a procedural assignment to a net.
//! inherited IEEE 1364-2005 9.2
//! reject E1247
module m(input clk, output q);
  always @(posedge clk) q <= 1'b0;
endmodule
