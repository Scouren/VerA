// --emit-rtlil: a constant wider than --emit-rtlil's fold limit.
//! reject E1275
module m(input a, output y);
  parameter P = {1048577{1'b1}} == 0;
  assign y = P;
endmodule
