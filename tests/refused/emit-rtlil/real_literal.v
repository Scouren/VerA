// --emit-rtlil: a real literal --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 3.5.2
//! reject E1225
module m(input a, output y);
  assign y = 1.5;
endmodule
