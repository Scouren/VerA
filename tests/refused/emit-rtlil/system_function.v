// --emit-rtlil: a system function --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 17
//! reject E1230
module m(input a, output [31:0] y);
  assign y = $random;
endmodule
