// --emit-rtlil: a range wider than RTLIL's 2^31 - 1 bits.
//! inherited IEEE 1364-2005 4.3.1
//! reject E1222
module m(input a);
  wire [32'h7fff_ffff:0] w;
endmodule
