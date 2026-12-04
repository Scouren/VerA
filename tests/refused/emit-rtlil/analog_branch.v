// --emit-rtlil: an analog branch --emit-rtlil does not lower.
//! lrm 3.12
//! reject E1211
module m(a, b);
  inout a, b;
  branch (a, b) br;
endmodule
