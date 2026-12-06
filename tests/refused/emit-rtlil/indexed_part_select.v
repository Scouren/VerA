// --emit-rtlil: an indexed part-select, which the RTLIL writer has no text for.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1109
module m(input [3:0] a, output [1:0] y);
  assign y = a[1 +: 2];
endmodule
