// --emit-rtlil: a switch primitive --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 7.5
//! reject E1210
module m(inout a, inout b);
  tran t(a, b);
endmodule
