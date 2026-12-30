//@ args: --run --std=1364-2005
// A design with delays under a bench of several processes: inputs that change with the clock, before and behind it, a look at
// every edge, in the middle, and right after an edge. As one function (src/backend/digital_fuse_settled.cpp) or by events the
// bench sees the same.
`timescale 1ns/1ps
module chip(input clk, input rn, input [7:0] a, input go, output [7:0] y, output reg [7:0] s, output now);
  wire [7:0] sum;
  reg [7:0] t, mem [0:7];  integer i;
  initial for (i = 0; i < 8; i = i + 1) mem[i] = i * 37;
  assign #1 sum = s + a;
  assign #0.5 y = sum ^ mem[t[2:0]];
  assign now = go & s[0];                 // without a delay
  always @(posedge clk or negedge rn)
    if (!rn) begin s <= 0; t <= 0; end
    else begin s <= y; t <= a; if (go) mem[s[2:0]] <= sum; end
endmodule
module top;
  reg clk, rn, go;  reg [7:0] a;  wire [7:0] y, s;  wire now;
  reg [31:0] early, edges, middle;  integer n;
  chip dut(clk, rn, a, go, y, s, now);
  always #5 clk = ~clk;
  always @(posedge clk) if (rn) a <= a * 5 + 1;          // with the clock, behind it
  always @(negedge clk) go = a[3];                       // away from it
  always @(posedge clk) edges = {edges, 1'b0} ^ y ^ s;   // what was there before the edge
  always @(negedge clk) if (rn) begin
    middle = {middle, 1'b0} ^ {y, s, now} ^ (middle >> 24);
    n = n + 1;
    if (n % 25 == 0) $display("%0d %h %h %h", n, edges, middle, early);
  end
  initial begin
    clk = 0; rn = 0; go = 0; a = 3; early = 0; edges = 0; middle = 0; n = 0;
    #12 rn = 1;
    repeat (40) @(posedge clk);
    repeat (3) begin
      @(posedge clk) #0.5 early = {early, 1'b0} ^ {y, s};   // sum is on its way
      #0.75 early = {early, 1'b0} ^ {y, s};
      @(posedge clk) #1.4 early = {early, 1'b0} ^ y;        // ... and y
      #0.2 early = {early, 1'b0} ^ y;
      repeat (12) @(negedge clk);
    end
    #1 rn = 0; #0.3 rn = 1;                                 // a reset with the clock high or low
    repeat (30) @(negedge clk);
    #0 early = {early, 1'b0} ^ {y, s, now};
    repeat (20) @(posedge clk);
    #5.5 a = 77; #0.1 early = {early, 1'b0} ^ y; #0.5 a = 78;
    repeat (60) @(posedge clk);
    $display("%h %h %h", edges, middle, early);
    $finish;
  end
endmodule
