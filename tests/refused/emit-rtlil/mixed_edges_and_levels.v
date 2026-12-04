// --emit-rtlil: an event control mixing edges and levels.
//! inherited IEEE 1364-2005 9.7.2
//! reject E1259
module m(input clk, input a, output reg q);
  always @(posedge clk or a) q <= a;
endmodule
