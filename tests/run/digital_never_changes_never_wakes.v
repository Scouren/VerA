//@ args: --run --std=1364-2005
// `always @(flag)` never runs, for `flag` never changes, whatever its first value: not even when a component leaves its
// kernel in the middle of a time step and what its clocks are is looked at again (Kernel::runPendingInCells).
`timescale 1ns/1ps
module path(A, B, Y); input A, B; output Y; nand (Y, B);
  specify (B *> Y) = 0.1; endspecify
endmodule
module first(D, CK, Q); input D, CK; output Q;
  reg flag, q; buf (Q, q);
  always @(posedge CK) q <= D;
  always @(flag) q <= 1'bx;
endmodule
module second(D, CK, Q); input D, CK; output Q;
  reg q; buf (Q, q);
  always @(posedge CK) q <= D;
endmodule
module third(D, CK, RN, Q); input D, CK, RN; output Q;
  reg q; buf (Q, q);
  always @(CK or RN) if (!RN) q <= 0; else q <= D;
endmodule
module chip(input clk, input a, output o);
  assign o = a3;
  assign a1 = a;
  assign a2 = a1;
  assign c1 = clk;
  assign c2 = c1;
  assign n3 = q2;
  assign a3 = a2;
  path p(n3, a3, late);
  assign n1 = q3;
  reg waits = 0;
  always @(posedge c2) waits <= #0.12 waits;
  assign late1 = late;
  assign n2 = n1;
  wire gated; and (gated, c2, nobody);
  first u1(n2, gated, w1);
  assign q1 = w1;
  second u2(late1, gated, w2);
  assign q2 = w2;
  third u3(n3, gated, , w3);
  assign q3 = w3;
endmodule
module top;
  reg clk;
  reg a;
  integer k, seed;
  chip dut(clk, a, );
  initial begin
    for (k = 0; k < 20; k = k + 1) begin
      a = $random(seed); clk = 1;
      $display("%0d %b%b%b %b", k, dut.q1, dut.q2, dut.q3, dut.late);
      #1.1 clk = 0;
      #1.1;
    end
    $display("%b", dut.u1.flag);
  end
endmodule
