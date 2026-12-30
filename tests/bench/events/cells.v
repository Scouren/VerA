// Library cells: UDPs behind module paths, with timing checks: a pipeline of 8 by 32 bits.
`ifndef N
`define N 100
`endif
`timescale 1ns/1ps
primitive p_dff(q, d, c, r, nt);
  output q; reg q; input d, c, r, nt;
  table // d c r nt : q : q+
    0 (01) 1 ? : ? : 0;  1 (01) 1 ? : ? : 1;  ? (10) 1 ? : ? : -;  ? (1x) 1 ? : ? : -;  ? (x0) 1 ? : ? : -;
    * ? 1 ? : ? : -;  ? ? 0 ? : ? : 0;  ? ? (01) ? : ? : -;  ? ? 1 * : ? : x;
  endtable
endprimitive
primitive p_mux(y, a, b, s);
  output y; input a, b, s;
  table 0 ? 0 : 0;  1 ? 0 : 1;  ? 0 1 : 0;  ? 1 1 : 1;  0 0 x : 0;  1 1 x : 1; endtable
endprimitive
module DFF(input D, CK, RN, output Q);
  reg nt; wire iq;
  p_dff(iq, D, CK, RN, nt); buf(Q, iq);
  specify
    (posedge CK => (Q +: D)) = (0.12, 0.14); (negedge RN => (Q +: 1'b0)) = 0.1;
    $setuphold(posedge CK, D, 0.05, 0.02, nt); $width(posedge CK, 0.2, 0, nt); $width(negedge CK, 0.2, 0, nt);
  endspecify
endmodule
module MUX2(input A, B, S, output Y);
  p_mux(Y, A, B, S);
  specify (A => Y) = (0.07, 0.08); (B => Y) = (0.06, 0.09); if (A) (S => Y) = 0.1; ifnone (S => Y) = 0.11; endspecify
endmodule
module XOR2(input A, B, output Y); xor(Y, A, B); specify (A, B *> Y) = (0.09, 0.08); endspecify endmodule
module cells;
  reg ck, rn; reg [31:0] in; wire [31:0] q [0:8]; integer n; reg [31:0] sum; genvar i, s;
  assign q[0] = in;
  generate for (s = 0; s < 8; s = s + 1) begin : st
    for (i = 0; i < 32; i = i + 1) begin : b
      wire m, x;
      MUX2 u1(q[s][i], q[s][(i + 5) % 32], q[s][(i + 11) % 32], m);
      XOR2 u2(m, q[s][(i + 1) % 32], x);
      DFF  u3(x, ck, rn, q[s + 1][i]);
    end
  end endgenerate
  initial begin
    ck = 0; rn = 0; in = 1; sum = 0; #3 rn = 1; #2;
    for (n = 0; n < `N; n = n + 1) begin
      #1 in = {in[30:0], in[31] ^ in[21] ^ in[1] ^ in[0]};
      #1 ck = 1; #2 ck = 0;
      sum = {sum[30:0], sum[31]} ^ q[8];
    end
    $display("%h", sum);
  end
endmodule
