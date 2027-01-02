//@ args: --run
// A flip-flop of a cell library (a primitive without a delay) gives its output at the clock edge itself, before anything that is written with `<=`. So a clock
// that the design or the bench divides with `<=` finds the new output, over buffers, too, and whether somebody watches them ($monitor, @(...)) or not.
`timescale 1ns/1ps
primitive dff_p(q, d, c, r); output q; reg q; input d, c, r;
  table ? ? 1 : ? : 0; 0 r ? : ? : 0; 1 r 0 : ? : 1; ? n 0 : ? : -; * ? 0 : ? : -; ? ? n : ? : -; endtable
endprimitive
module cell_(output q, input d, input ck, input rn); wire i, r; not (r, rn); dff_p u(i, d, ck, r); buf (q, i); endmodule
module block(input clk, input rst_n, input half, input d, output p, output reg q, output reg h);
  wire c;
  reg div;
  cell_ u(c, d, clk, rst_n);
  buf (p, c);
  always @(posedge clk or negedge rst_n) if (!rst_n) div <= 0; else div <= ~div;
  always @(posedge div) q <= p;
  always @(posedge half) h <= ~p;
endmodule
module digital_udp_settles_first;
  reg clk = 0, rst_n = 1, half = 0, want = 1'bx; reg [6:0] s = 7'h5b; wire [1:0] p, q, h; integer i, good = 0, bad = 0, seen = 0;
  block watched(clk, rst_n, half, s[0], p[0], q[0], h[0]);
  block alone(clk, rst_n, half, s[0], p[1], q[1], h[1]);
  initial $monitor("%b at %0t", p[0], $time);
  initial forever @(p[0]) seen = seen + 1;
  initial begin #22; forever @(posedge clk) half <= ~half; end
  initial begin
    #2 rst_n = 0; #20 rst_n = 1;
    for (i = 0; i < 100; i = i + 1) begin
      if (i == 20) $monitoroff;
      #3 s = {s[5:0], s[6] ^ s[5]};
      #2 if (i % 2 == 0) want = s[0];     // the edges at which both clocks rise
      clk = 1; #5 clk = 0;
      if (q === {2{want}} && h === ~{2{want}}) good = good + 1; else begin bad = bad + 1; $display("%0t: %b %b, not %b", $time, q, h, want); end
    end
    $display("%0d good %0d bad, %0d changes", good, bad, seen);
    $finish;
  end
endmodule
