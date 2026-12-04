// --emit-rtlil: an expression no synthesizable design has here.
//! inherited IEEE 1364-2005 5
//! reject E1229
module m(input a, output y);
  assign y = '{a};
endmodule
