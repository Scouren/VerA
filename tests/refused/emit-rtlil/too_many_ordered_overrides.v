// --emit-rtlil: more ordered parameter overrides than the module declares.
//! inherited IEEE 1364-2005 12.2.2.1
//! reject E1272
module c(input a);
  parameter P = 1;
endmodule
module m(input a);
  c #(1, 2) u(a);
endmodule
