// --emit-rtlil: a select of something that is not a declared name.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1240
module m(input [3:0] a, output y);
  assign y = {a, a}[0];
endmodule
