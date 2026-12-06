// --emit-rtlil: a range whose bounds do not fit RTLIL's 32-bit wire offset.
//! inherited IEEE 1364-2005 4.3.1
//! reject E1221
module m(input a);
  wire [34'h3_0000_0001:34'h3_0000_0000] w;
endmodule
