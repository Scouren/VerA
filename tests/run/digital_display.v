//@ args: --run
// The display tasks of IEEE 1364-2005 17.1: every conversion, the automatic field sizes
// of 17.1.1.3, x and z digits (17.1.1.4), strings (17.1.1.7), %t with $timeformat
// (17.3.2), the b/o/h task variants, $write, and null arguments.
`timescale 1ns/10ps
module top;
  reg [11:0] v;
  reg signed [7:0] s;
  reg [8*5:1] str;
  real r;
  integer i;
  initial begin
    v = 12'hA5C; s = -8'sd5; i = 42; r = 3.14159;
    $display("[%d] [%0d] [%6d] [%-6d] [%06d]", v, v, v, v, v);
    $display("[%d] [%0d] [%d]", s, s, i);
    $display("[%h] [%o] [%b] [%0h] [%x] [%H]", v, v, v, 12'h00f, v, v);
    $display("[%c] [%s] [%8s] [%0s]", 8'h41, "hi", "hi", "hi");
    str = "ab";
    $display("[%s] [%0s] [%d]", str, str, str[8:1]);
    $display("[%e] [%f] [%g] [%.2f] [%8.3f]", r, r, r, r, r);
    $display("[%m] 100%% done");
    v = 12'bxxxx_zzzz_x01z;
    $display("[%h] [%o] [%d] [%b]", v, v, v, v);
    v = 12'bx; $display("[%h] [%d] [%0d]", v, v, v);
    v = 12'bz; $display("[%h] [%d]", v, v);
    $display(v,, s, "tail", i);
    $displayb(4'd5,, 4'd10); $displayo(9'd64); $displayh(16'd255);
    $write("no newline,"); $write(" %0d\n", i);
    #1.25 $display("[%t] [%0t] time=%0d real=%0.2f", $time, $realtime, $time, $realtime);
    $timeformat(-9, 2, " ns", 10);
    $display("[%t] [%0t]", $realtime, $realtime);
  end
endmodule
