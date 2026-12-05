// --emit-rtlil: a parameter default --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 12.2
//! reject E1223
module m(input a);
  parameter P = $random;
endmodule
