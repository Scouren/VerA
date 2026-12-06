// --emit-rtlil: a wreal port --emit-rtlil does not lower.
//! lrm 3.7
//! reject E1214
module m(a);
  input a;
  wreal a;
endmodule
