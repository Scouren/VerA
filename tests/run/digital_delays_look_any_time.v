//@ args: --run --std=1364-2005
// Module paths and `assign #d`, read just before and just after every arrival: while nobody looks a program runs such
// a design in steps without delays (src/dig/settled.cpp), and nobody may see that. A cycle is 10 ns, the longest way
//   clk -(0.05)-> ck -(0.12, 0.13)-> q -(0.02, 0.03)-> n -(#0.4)-> late -(0.07, 0.06)-> sum
`timescale 1ns/1ps
module BUFX(A, Y);
  input A; output Y;
  buf (Y, A);
  specify (A => Y) = 0.05; endspecify
endmodule
module INVX(A, Y);
  input A; output Y;
  not (Y, A);
  specify (A => Y) = (0.02, 0.03); endspecify
endmodule
module XORX(A, B, Y);
  input A, B; output Y;
  xor (Y, A, B);
  specify (A => Y) = (0.07, 0.06); (B => Y) = (0.07, 0.06); endspecify
endmodule
module DFFR(D, CK, RN, Q);
  input D, CK, RN; output Q; reg q, NOTIFIER;
  buf (Q, q);
  always @(posedge CK or negedge RN) if (!RN) q <= 0; else q <= D;
  specify
    (CK => Q) = (0.12, 0.13); (RN => Q) = 0.1;
    $setuphold(posedge CK, D, 0.05, 0.02, NOTIFIER);
    $recovery(posedge RN, posedge CK, 0.05, NOTIFIER);
    $width(posedge CK, 0.5, 0, NOTIFIER);
  endspecify
endmodule
module chip(input clk, input rn, input a, output [4:0] o);
  wire ck, q, n, late, sum, r;
  BUFX b(clk, ck);
  DFFR f(sum, ck, rn, q);
  INVX i(q, n);
  assign #0.4 late = n;
  XORX x(late, a, sum);
  DFFR g(sum, ck, rn, r);
  assign o = {q, n, late, sum, r};
endmodule
module top;
  reg clk = 0, rn = 0, a = 0;  wire [4:0] o;  integer k, seen = 0;  real t;
  chip dut(clk, rn, a, o);
  task cycle;  // nobody looks before all is over
    begin
      clk = 1; #5 clk = 0; #5 seen = {seen, 1'b0} ^ o ^ (seen >> 20);
    end
  endtask
  task look(input real at);  // 1 ps before and behind
    begin
      clk = 1;
      #(at - 0.001) $write("%t %b ", $realtime, o);
      #0.002 $write("%b ", o);
      #(5 - at) clk = 0;
      #4.999 $display("%b", o);
    end
  endtask
  initial begin
    $timeformat(-9, 3, "", 9);
    #10 rn = 1;
    #5;
    for (k = 0; k < 6; k = k + 1) begin
      repeat (20 + k) cycle;
      a = k; #0.5;
      look(0.05); look(0.17); look(0.18); look(0.2); look(0.21); look(0.6); look(0.61); look(0.67); look(0.68);
      repeat (3) cycle;
      $display("%h", seen);
    end
    for (t = 0.01; t < 0.9; t = t + 0.03) look(t);  // ... and everywhere between
    repeat (30) cycle;
    // A clock that is too fast for the longest way: the checks speak, and the registers take what is there.
    repeat (6) begin clk = 1; #0.55 clk = 0; #0.3; end
    #5 $display("%b %b %b", o, dut.f.NOTIFIER, dut.g.NOTIFIER);
    repeat (30) cycle;
    $display("%h", seen);
  end
endmodule
