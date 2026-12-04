// --emit-rtlil: a `$clog2` of a non-constant.
//! inherited IEEE 1364-2005 17.11.1
//! reject E1231
module m(input [3:0] a, output [31:0] y);
  assign y = $clog2(a);
endmodule
