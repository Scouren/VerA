// --emit-rtlil: a select of a select as an assignment target.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1248
module m(input clk);
  reg [3:0] r;
  always @(posedge clk) r[1][0] <= 1'b0;
endmodule
