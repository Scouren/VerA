// --emit-rtlil: a part-select bound --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1236
module m(input [3:0] a, input [1:0] i, output [1:0] y);
  assign y = a[i:0];
endmodule
