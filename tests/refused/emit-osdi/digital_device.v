// --emit-osdi: a .v design, whose OSDI wrapper is not built.
//! reject E1110
module inv(input a, output y);
  assign y = ~a;
endmodule
