// --emit-rtlil: a concatenation wider than --emit-rtlil's constant limit.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1278
module m(input a, output y);
  wire [16777215:0] w = {16777216{a}};
  assign y = ^{w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w};
endmodule
