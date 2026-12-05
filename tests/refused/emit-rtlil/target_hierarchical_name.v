// --emit-rtlil: an assignment target that is not a declared name.
//! lrm A.8.5
//! reject E1244
module c;
  reg r;
endmodule
module m(input clk);
  c u();
  always @(posedge clk) u.r <= 1'b0;
endmodule
