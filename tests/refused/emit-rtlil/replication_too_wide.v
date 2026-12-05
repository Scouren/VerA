// --emit-rtlil: a replication wider than --emit-rtlil's constant limit.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1235
module m(input a, output y);
  assign y = {32'h7fff_ffff{2'b01}};
endmodule
