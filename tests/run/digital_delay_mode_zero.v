//@ args: --run --std=1364-2005 --delay-mode=zero
// --delay-mode=zero: the cells answer when their inputs change, no check fires, and the delays
// of the design's own procedures stay (IEEE 1364-2005 Annex D.6), whatever `delay_mode_* the
// cells ask for.
`timescale 1ns/1ps
`delay_mode_path
module AND2(output X, input A, B);
  and #0.4 (X, A, B);
  specify
    (A => X) = (0.21, 0.32);
    (B => X) = (0.25, 0.36);
  endspecify
endmodule
module DFF(output Q, input C, D);
  reg q, bad;
  always @(posedge C) q <= D;
  always @(bad) q <= 1'bx;
  buf (Q, q);
  specify
    (posedge C => (Q +: D)) = 0.4;
    $setup(D, posedge C, 1.5, bad);
    $width(posedge C, 8, 0, bad);
  endspecify
endmodule
`resetall
`timescale 1ns/1ps
module tb;
  reg clk = 0, d = 0;
  wire q, x;
  DFF u0(q, clk, d);
  AND2 u1(x, q, d);
  always @(q) if ($realtime > 0) $display("%0.3f q=%b", $realtime, q);
  always @(x) if ($realtime > 0) $display("%0.3f x=%b", $realtime, x);
  always #5 clk = ~clk;
  initial begin
    #14 d = 1;             // 1 before the edge at 15: inside the setup time
    #10 d <= #2 0;         // at 26: after the edge at 25
    #20 $finish;
  end
endmodule
