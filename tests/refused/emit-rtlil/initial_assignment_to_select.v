// --emit-rtlil: an initial assignment to a select.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1253
module m(input clk);
  reg [3:0] r;
  initial r[0] = 1'b0;
  always @(posedge clk) r <= ~r;
endmodule
