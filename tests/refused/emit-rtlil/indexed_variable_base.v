// --emit-rtlil: an indexed part-select with a variable base.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1239
module m(input [3:0] a, input [1:0] i, output [1:0] y);
  assign y = a[i+:2];
endmodule
