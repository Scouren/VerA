// --emit-rtlil: a task --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.2
//! reject E1206
module m(input clk, output reg q);
  task t; begin end endtask
  always @(posedge clk) q <= ~q;
endmodule
