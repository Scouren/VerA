// --emit-rtlil: a connect module --emit-rtlil does not lower.
//! lrm 7.8
//! reject E1203
//! reject-next E1100
connectmodule c(a, d);
  input a;
  output d;
endmodule
