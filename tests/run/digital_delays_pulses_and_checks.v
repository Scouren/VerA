//@ args: --run --std=1364-2005
// Pulse limits (14.6), pulsestyle_ondetect and showcancelled, and timing checks with notifiers, beside many cycles in which
// nothing of that happens: what those leave behind (x in a register, a notifier that has toggled) is the same whether
// a program had been running without delays before or not.
`timescale 1ns/1ps
module narrow(A, B, Y);
  parameter LATE = 0;
  input A, B; output Y;
  xor (Y, A, B);
  specify
    specparam PATHPULSE$ = (0.1, 0.3);
    (A => Y) = 0.4; (B => Y) = 0.4;
  endspecify
endmodule
module detect(A, B, Y);
  input A, B; output Y;
  xor (Y, A, B);
  specify
    pulsestyle_ondetect Y; showcancelled Y;
    (A => Y) = (0.4, 0.2); (B => Y) = (0.4, 0.2);
  endspecify
endmodule
module cell_ff(D, CK, Q);
  input D, CK; output Q; reg q, n;
  buf (Q, q);
  always @(posedge CK) q <= D;
  specify (posedge CK => (Q +: D)) = 0.15; $setuphold(posedge CK, D, 0.3, 0.2, n); endspecify
endmodule
primitive dff(q, d, c, n);
  output q; reg q; input d, c, n;
  table
    0 r ? : ? : 0;
    1 r ? : ? : 1;
    ? n ? : ? : -;
    * ? ? : ? : -;
    ? ? * : ? : x;
  endtable
endprimitive
module cell_udp(D, CK, Q);
  input D, CK; output Q; reg n;
  dff (Q, D, CK, n);
  specify (CK => Q) = (0.15, 0.17); $setup(D, posedge CK, 0.3, n); $hold(posedge CK, D, 0.2, n); $period(posedge CK, 3, n); endspecify
endmodule
module top;
  reg clk = 0, a = 0, b = 0;  integer k, gap;  wire y, z, q, r, s;
  narrow u(a, b, y);
  detect v(a, b, z);
  cell_ff f(y, clk, q);
  cell_udp g(q, clk, r);
  cell_udp h(z, clk, s);
  task cycles(input integer n);
    repeat (n) begin
      #2 a = ~a; #2 clk = 1; #4 clk = 0; #2;
    end
  endtask
  initial begin
    cycles(12);
    $display("start  %b%b%b%b%b %b%b%b", y, z, q, r, s, f.n, g.n, h.n);
    for (gap = 50; gap < 500; gap = gap + 60) begin  // two changes so many ps apart: a pulse
      a = ~a; #(gap / 1000.0) b = ~b;
      #0.05 $write("%4d %b%b", gap, y, z);
      #0.1 $write(" %b%b", y, z);
      #0.1 $write(" %b%b", y, z);
      #0.1 $write(" %b%b", y, z);
      #0.2 $display(" %b%b  %b%b%b", y, z, q, r, s);
      #1 cycles(7);
    end
    $display("pulses %b%b%b%b%b %b%b%b", y, z, q, r, s, f.n, g.n, h.n);
    for (k = -5; k <= 5; k = k + 1) begin  // the data moves so many tenths before or behind the clock
      #2 if (k < 0) begin a = ~a; #(-k / 10.0) clk = 1; end
      else begin clk = 1; #(k / 10.0) a = ~a; end
      #4 clk = 0;
      #2 $write("%3d %b%b%b%b%b %b%b%b ", k, y, z, q, r, s, f.n, g.n, h.n);
      cycles(3);
      $display("%b%b%b%b%b", y, z, q, r, s);
    end
    #2 clk = 1; #1 clk = 0; #0.5 clk = 1; #1 clk = 0;  // $period
    #1 $display("period %b%b%b %b%b%b", q, r, s, f.n, g.n, h.n);
    cycles(9);
    $display("end    %b%b%b%b%b %b%b%b", y, z, q, r, s, f.n, g.n, h.n);
  end
endmodule
