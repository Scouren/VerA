// --emit-rtlil: a procedural continuous assignment.
//! inherited IEEE 1364-2005 9.3
//! reject E1261
module m(input clk, output reg q);
  always @(posedge clk) assign q = 1'b0;
endmodule
