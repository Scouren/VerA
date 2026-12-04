// --emit-rtlil: an indexed part-select width --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1237
module m(input [3:0] a, input [1:0] i, output [1:0] y);
  assign y = a[0+:i];
endmodule
