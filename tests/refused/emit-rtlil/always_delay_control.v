// --emit-rtlil: an always block that waits on a delay or a level.
//! inherited IEEE 1364-2005 9.7
//! reject E1258
module m(input clk, output reg q);
  always #1 q = ~q;
endmodule
