// --emit-rtlil: an always block without an event control.
//! inherited IEEE 1364-2005 9.9.2
//! reject E1257
module m(input clk, output reg q);
  always q = ~q;
endmodule
