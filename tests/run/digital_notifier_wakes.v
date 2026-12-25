//@ args: --run --std=1364-2005 -w
// A timing check toggles its notifier (IEEE 1364-2005 15.5): the process that waits for it runs,
// though no statement of the source writes the variable.
`timescale 1ns/1ps
module DFF(output Q, input C, D);
  reg q, bad;
  always @(posedge C) q <= D;
  always @(bad) q <= 1'bx;
  buf (Q, q);
  specify
    $width(posedge C, 8, 0, bad);
  endspecify
endmodule
module tb;
  reg clk = 0, d = 0;
  wire q;
  DFF u0(q, clk, d);
  always @(q) if ($realtime > 0) $display("%0.3f q=%b", $realtime, q);
  initial begin
    #5 clk = 1; #5 clk = 0;            // 5 wide: too narrow
    #5 clk = 1; #9 clk = 0;            // 9 wide: well
    #5 d = 1; #1 clk = 1; #7 clk = 0;  // 7 wide
    #5 $finish;
  end
endmodule
