// --emit-rtlil: an indexed part-select width that is zero or negative.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1238
//! reject-next E1100
module m(input [3:0] a, output y);
  assign y = a[0+:0];
endmodule
