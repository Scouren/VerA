// --emit-rtlil: an array of gate instances --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 7.1.5
//! reject E1269
module m(input [1:0] a, output [1:0] y);
  not g [1:0] (y, a);
endmodule
