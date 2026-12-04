// --emit-rtlil: a function call --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.4
//! reject E1228
module m(input a, output y);
  assign y = f(a);
endmodule
