// --emit-rtlil: an assignment target that is not a name, a select or a concatenation.
//! lrm A.8.5
//! reject E1245
module m(input a, output y);
  assign f(y) = a;
endmodule
