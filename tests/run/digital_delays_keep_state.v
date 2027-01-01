//@ args: --run --std=1364-2005
// What keeps state behind delays: a pulse as short as the difference of two ways sets it. A design with such pulses
// stays with the event queue; one without them may run in steps without delays (src/dig/plan_delays.cpp). Each block
// prints what no zero-delay simulation would.
`timescale 1ns/1ps
module pulses(input clk, input d, output reg [3:0] byClock, output reg set, output reg latch, output reg [3:0] byNet,
              output reg [3:0] byEvent);
  wire late, pulse, dn, quiet;
  event e;
  initial begin byClock = 0; set = 0; latch = 0; byNet = 0; byEvent = 0; end
  not #0.3 (late, clk);
  and #0.1 (pulse, clk, late);          // 0.3 long after each rising edge
  not #0.2 (dn, d);
  or #0.1 (quiet, d, dn);               // low for 0.2 when d falls: dn is still 0
  always @(posedge pulse) byClock <= byClock + 1;
  always @(posedge clk or negedge quiet) if (!quiet) set <= 1; else set <= 0;
  always @* if (pulse) latch = d;
  always @(quiet) byNet = byNet + 1;
  always @(posedge quiet) -> e;
  always @(e) byEvent = byEvent + 1;
endmodule
primitive dffs(q, d, c, s);  // set by a low level of s
  output q; reg q; input d, c, s;
  table
    ? ? 0 : ? : 1;
    0 r 1 : ? : 0;
    1 r 1 : ? : 1;
    ? n 1 : ? : -;
    * ? 1 : ? : -;
    ? ? r : ? : -;
  endtable
endprimitive
module cells(input clk, input d, output q, output p);
  wire dn, quiet, s;
  not #0.2 (dn, d);
  or #0.1 (quiet, d, dn);
  dffs a(q, 1'b0, clk, quiet);          // the dip sets it, until the next edge
  assign #0.1 s = d | dn;
  dffs b(p, 1'b0, clk, 1'b1);
endmodule
module divided(input clk, output reg [3:0] n);   // data of the first clock, taken with one that hangs on it
  reg half, x;
  initial begin half = 0; x = 0; n = 0; end
  always @(posedge clk) half <= #0.1 ~half;
  always @(posedge clk) x <= #0.05 ~x;
  always @(posedge half) n <= {n[2:0], x};       // x has moved before half has
endmodule
module skewed(input clk, input d, output reg a, output reg b);   // b's clock comes after a has changed
  wire late;
  assign #0.2 late = clk;
  always @(posedge clk) a <= #0.1 d;
  always @(posedge late) b <= a;
endmodule
module top;
  reg clk = 0, d = 0;  integer k;
  wire [3:0] c, n, v, h;  wire s, l, q, p, a, b;
  pulses u(clk, d, c, s, l, n, v);
  cells w(clk, d, q, p);
  divided x(clk, h);
  skewed y(clk, d, a, b);
  initial
    for (k = 0; k < 40; k = k + 1) begin
      #5 clk = 1;
      #2 d = k[0] ^ k[2] ^ k[3];
      #3 clk = 0;
      if (k % 4 == 3) $display("%0d %h %b %b %h %h  %b%b  %h  %b%b", k, c, s, l, n, v, q, p, h, a, b);
    end
endmodule
