// --emit-rtlil: an ordered port connection to a module this source does not declare.
//! inherited IEEE 1364-2005 12.3.6
//! reject E1274
//! reject-next E1100
module m(input a);
  ext u(a);
endmodule
