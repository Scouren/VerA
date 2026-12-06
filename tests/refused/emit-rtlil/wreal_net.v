// --emit-rtlil: a wreal net --emit-rtlil does not lower.
//! lrm 3.7
//! reject E1215
module m(input a);
  wreal w;
endmodule
