//@ args: --run
// A block that keeps its value, behind a flip-flop that is a primitive without a delay: it runs once, when the output changes, and finds the register
// that its list leaves out as it was before the `<=` of the same edge. With `<= #1` beside it and a dump the kernels of a program stop in that very moment;
// what the block has heard by then it must not hear again. ($monitor: the block has events of its own.)
`timescale 1ns/1ps
primitive dff_p(q, d, c, r); output q; reg q; input d, c, r;
  table ? ? 1 : ? : 0; 0 r 0 : ? : 0; 1 r 0 : ? : 1; ? n 0 : ? : -; * ? 0 : ? : -; ? ? n : ? : -; endtable
endprimitive
module lane #(parameter ID = 0) (input clk, input rst, input [7:0] s, output c, output reg r, output reg h);
  reg [1:0] late = 1;
  dff_p f(c, s[ID], clk, rst);
  always @(posedge clk) r <= s[ID + 3] ^ r;
  always @(posedge clk) late <= #1 {late[0], ~late[1]};
  always @(c) h = r;
  initial r = 0;
endmodule
module digital_leave_told_once;
  reg clk, rst; reg [7:0] s = 8'h5a; wire [3:0] c, r, h; reg [3:0] was_c, was_r, m; integer i, good = 0, bad = 0;
  lane #(0) a(clk, rst, s, c[0], r[0], h[0]);
  lane #(1) b(clk, rst, s, c[1], r[1], h[1]);
  lane #(2) d(clk, rst, s, c[2], r[2], h[2]);
  lane #(3) e(clk, rst, s, c[3], r[3], h[3]);
  initial $monitor("m %0t %b %b %b", $time, c, r, h);
  initial begin $dumpfile("digital_leave_told_once.vcd"); $dumpvars(0); end
  initial begin
    #1 clk = 0; rst = 0; #1 rst = 1; #1 rst = 0;
    for (i = 0; i < 200; i = i + 1) begin
      #2 s = {s[6:0], s[7] ^ s[5] ^ s[4] ^ s[3]};
      #3 was_c = c; was_r = r; m = h; clk = 1;
      #4 m = (c ^ was_c) & was_r | ~(c ^ was_c) & m;
      if (h === m) good = good + 1;
      else begin bad = bad + 1; if (bad < 4) $display("%0t: %b not %b", $time, h, m); end
      #1 clk = 0;
    end
    $display("%0d good %0d bad", good, bad);
    $finish;
  end
endmodule
