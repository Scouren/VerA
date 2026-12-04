// --emit-rtlil: a variable bit select of an ascending vector.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1242
module m(input [0:3] a, input [1:0] i, output y);
  assign y = a[i];
endmodule
