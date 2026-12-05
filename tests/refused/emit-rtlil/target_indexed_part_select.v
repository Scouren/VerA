// --emit-rtlil: an indexed part-select as an assignment target.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1249
module m(input clk);
  reg [3:0] r;
  always @(posedge clk) r[0+:2] <= 2'b0;
endmodule
