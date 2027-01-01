//@ args: --run
// `q <= #d x` (IEEE 1364-2005 9.2.2, 9.7.7): the value of now, written d later, whatever the clock does until then: with a period of 10
// for d shorter than the pulse, as long as it, as long as the period and longer; two delays on one clock; a reset between.
`timescale 1ns / 1ps
module count #(parameter D = 1) (input clk, input rst, output reg [7:0] n, output [7:0] twice);
  assign twice = n + n;
  always @(posedge clk or posedge rst) if (rst) n <= #D 0; else n <= #D twice + 1 - n;
endmodule
module mixed(input clk, input rst, output reg [7:0] a, output reg [7:0] b);
  always @(posedge clk) if (rst) a <= 0; else a <= a + 1;
  always @(posedge clk) if (rst) b <= #1.5 0; else b <= #1.5 a;
endmodule
module top;
  reg clk, rst; wire [7:0] n [0:6]; wire [7:0] t [0:6]; wire [7:0] a, b; integer i;
  count #(0) c0(clk, rst, n[0], t[0]);
  count #(1) c1(clk, rst, n[1], t[1]);
  count #(5) c2(clk, rst, n[2], t[2]);
  count #(9) c3(clk, rst, n[3], t[3]);
  count #(10) c4(clk, rst, n[4], t[4]);
  count #(11) c5(clk, rst, n[5], t[5]);
  count #(0.25) c6(clk, rst, n[6], t[6]);
  mixed m(clk, rst, a, b);
  task show; $display("%0t %h %h %h %h %h %h %h  %h %h %h", $realtime, n[0], n[1], n[2], n[3], n[4], n[5], n[6], t[1], a, b); endtask
  initial begin
    clk = 0; rst = 1; repeat (3) begin #5 clk = 1; #5 clk = 0; end #12 rst = 0; #1;
    repeat (3) begin #5 clk = 1; repeat (4) begin show; #1; end show; #1 clk = 0; end           // every tick
    for (i = 0; i < 40; i = i + 1) begin #5 clk = 1; #5 clk = 0; end #4 show;
    #5 clk = 1; #1 show; rst = 1; show; #1 rst = 0; #2 show; #1 clk = 0; #12 show;                // the reset comes in between
    for (i = 0; i < 40; i = i + 1) begin #5 clk = 1; #1 rst = 0; #4 clk = 0; end #14 show;
    for (i = 0; i < 40; i = i + 1) begin #0.5 clk = 1; #0.5 clk = 0; end show; #14 show;         // a faster clock
    $finish;
  end
endmodule
