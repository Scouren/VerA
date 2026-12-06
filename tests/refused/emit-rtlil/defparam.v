// --emit-rtlil: a defparam --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.2.1
//! reject E1205
module c;
  parameter P = 1;
endmodule
module m;
  c u();
  defparam u.P = 2;
endmodule
