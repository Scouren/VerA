// --emit-rtlil: a name not declared in its module.
//! inherited IEEE 1364-2005 4.5
//! reject E1224
module m(input a, output y);
  assign y = nope;
endmodule
