// --emit-rtlil: a loop --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.6
//! reject E1263
module m(input clk, output reg [3:0] q);
  integer i;
  always @(posedge clk) for (i = 0; i < 4; i = i + 1) q[i] <= 1'b0;
endmodule
