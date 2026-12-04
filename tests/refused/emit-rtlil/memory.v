// --emit-rtlil: a memory --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 4.9.3
//! reject E1217
module m(input a);
  reg [3:0] mem [0:1];
endmodule
