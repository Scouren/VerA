// --emit-rtlil: a real parameter read in an expression.
//! inherited IEEE 1364-2005 12.2
//! reject E1232
module m(input a, output y);
  parameter real R = 1.5;
  assign y = R;
endmodule
