//@ args: --run --std=1364-2005
// `q <= #0.035 d;` takes `d` as it is at the edge, though a path delay changes `d` before the update is there: also when
// that change makes the component leave its kernel, for the logic between its clocks reads the same net.
`timescale 1ns/1ps
module copy(A, Y); input A; output Y; buf (Y, A); specify (A => Y) = 0.025; endspecify endmodule
module slow(A, Y); input A; output Y; buf (Y, A); specify (A => Y) = (0.135, 0.044); endspecify endmodule
primitive low(q, d, c, n);
  output q; reg q; input d, c, n;
  table 0 r ? : ? : 0; endtable
endprimitive
module cell_low(input D, input CK, output Q); wire none; low (Q, D, CK, none); endmodule
module chip(clk, unused, a, o);
  input clk, unused, a; output [3:0] o;
  wire d, d1, d2, late, b1, b2, c1, w, q2, q3;  reg q, m, seen;
  assign #0.01 d1 = a;
  assign b1 = clk, b2 = clk, d = a;
  copy c(b1, c1);
  assign #0.107 w = d;
  assign d2 = d1;
  cell_low u(d2, b2, q2);
  slow s(q3, late);
  assign #0.015 e = c1;
  always @(posedge e) q <= #0.035 late;
  always @(posedge c1) m <= q2;
  assign q3 = m;
  initial if (clk === 2) seen = w;
  assign o = {q};
endmodule
module top;
  reg clk = 0, a;  wire [3:0] o;
  chip dut(clk, , a, o);
  initial begin clk = 0; #78 $finish; end
  initial forever #1.3 clk = ~clk;
  always @(clk) a <= $random;
  always @(clk) $display("%b", o);
endmodule
