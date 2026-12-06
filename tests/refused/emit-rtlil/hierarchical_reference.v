// --emit-rtlil: a hierarchical reference --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.5
//! reject E1227
module c(output w);
  assign w = 1'b0;
endmodule
module m(output y);
  wire t;
  c u(t);
  assign y = u.w;
endmodule
