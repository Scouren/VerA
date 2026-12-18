//@ check: vpi
//@ run: specify.c
// Module paths, timing checks and inter-module paths as VPI objects (IEEE 1364-2005
// 26.6.15-26.6.17, 27.8, 27.29; Verilog-AMS 12.11, 12.22, 12.29), the action callbacks
// of procedural assign/force/disable and of timing violations (27.33.1, 27.33.3), and
// callbacks reached from objects and time queues (26.6.39).
`timescale 1ns/1ns
module gcell(a, b, clk, d, y, q);
  input a, b, clk, d;
  output y, q;
  reg q, notif;
  and (y, a, b);
  always @(posedge clk) q = d;
  specify
    (a => y) = (2, 3);
    if (b) (b *> y) = 4;
    (posedge clk => (q : d)) = (1, 2, 3, 4, 5, 6);
    $setup(d, posedge clk, 5, notif);
    $width(posedge clk, 10);
  endspecify
endmodule
module top;
  reg a, b, clk, d, r;
  wire y, q, y2, q2;
  gcell u1(a, b, clk, d, y, q);
  gcell u2(y, b, clk, d, y2, q2);
  initial begin : main
    a = 0; b = 1; clk = 0; d = 0; r = 0;
    #3 d = 1;
    #2 clk = 1;
    assign r = 1;
    #1 deassign r;
    force r = 0;
    #1 release r;
    disable inner;
  end
  initial begin : inner
    #20 $display("not reached");
  end
endmodule
