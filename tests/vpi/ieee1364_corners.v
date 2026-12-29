//@ check: vpi
//@ run: ieee1364_corners.c
//@ args: --std=1364-2005
// IEEE 1364-2005 clauses 26, 27 at the corners: bits beyond the fourth, words by a variable index, delays on
// single bits, times that do not fit, handles that are none.
`timescale 1ns / 1ns
module fine(input [9:0] a, output y, inout z);
endmodule
`timescale 100ns / 1ns
module coarse(input i, output o);
  and #1 g(o, i, i);
  assign #2 p = i;
  initial begin : blk
    #1 $check(i);
  end
endmodule
`timescale 1ns / 1ns
module top;
  reg [3:0] v = 0;
  reg [9:0] w = 0;
  reg [7:0] m [0:3];
  integer k = 2, count [0:3]; event e;
  wire y, z, o;
  fine u(.a({w[4:0], w[9:5]}), .y(y), .z(z));
  coarse c(.i(y), .o(o));
  initial begin
    m[k] = $random(k);
    #150 -> e;
    #50 $finish;
  end
endmodule
