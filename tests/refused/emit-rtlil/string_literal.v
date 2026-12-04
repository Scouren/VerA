// --emit-rtlil: a string literal --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 3.6
//! reject E1226
module m(input a, output [7:0] y);
  assign y = "a";
endmodule
