// --emit-rtlil: a select of a parameter.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1241
module m(input a, output y);
  parameter [3:0] P = 4'b1010;
  assign y = P[1];
endmodule
