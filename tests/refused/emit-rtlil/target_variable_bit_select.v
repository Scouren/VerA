// --emit-rtlil: a variable bit select as an assignment target.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1250
module m(input clk, input [1:0] i);
  reg [3:0] r;
  always @(posedge clk) r[i] <= 1'b0;
endmodule
