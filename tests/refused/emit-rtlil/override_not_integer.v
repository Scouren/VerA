// --emit-rtlil: a parameter override --emit-rtlil cannot fold to an integer.
//! inherited IEEE 1364-2005 12.2.2
//! reject E1273
module c(input a);
  parameter P = 1;
endmodule
module m(input a);
  c #(.P(1.5)) u(a);
endmodule
