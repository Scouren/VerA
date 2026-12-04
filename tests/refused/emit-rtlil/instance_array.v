// --emit-rtlil: an array of module instances --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.1.2
//! reject E1270
module c(input a);
endmodule
module m(input [1:0] a);
  c u [1:0] (a);
endmodule
