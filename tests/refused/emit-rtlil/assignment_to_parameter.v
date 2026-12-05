// --emit-rtlil: an assignment to a parameter.
//! inherited IEEE 1364-2005 4.10
//! reject E1246
module m(input clk, output reg q);
  parameter P = 1;
  always @(posedge clk) P <= 0;
endmodule
