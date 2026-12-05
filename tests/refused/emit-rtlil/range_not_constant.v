// --emit-rtlil: a range --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 4.3.1
//! reject E1220
module m(input a);
  wire [$random:0] w;
endmodule
