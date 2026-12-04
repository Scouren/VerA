// --emit-rtlil: a net array --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 4.9
//! reject E1216
module m(input a);
  wire w [0:1];
endmodule
