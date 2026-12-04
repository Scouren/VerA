// --emit-rtlil: a constant select outside the declared range.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1243
module m(input [3:0] a, output y);
  assign y = a[7];
endmodule
