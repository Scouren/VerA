// --emit-rtlil: an ordered parameter override of a module this source does not declare.
//! inherited IEEE 1364-2005 12.2.2.1
//! reject E1271
//! reject-next E1100
module m(input a);
  ext #(1) u(a);
endmodule
