//@ args: --run
// `rare` changes seldom and u2 keeps what `b` was then. When a component leaves its kernel its registers go back to the event queue's cells, and the
// logic behind them is brought up to date: that was taken for a change of `rare`, and u2 took the `b` of now.
module dut(input clk, input rst, input [7:0] cfg, input [7:0] d, output [32:0] q, output [7:0] q2);
  parameter P = 0;
  reg [32:0] a, b, never, keep; reg [15:0] m [0:3]; reg [3:0] rare; reg [7:0] cnt;
  always @(posedge clk) if (rst) begin cnt <= 0; rare <= 0; end
    else begin cnt <= cnt + 1; if (cnt[4:0] == 1) rare <= rare + 3; end
  always @(posedge clk) if (rst) a <= P + 5; else a <= a + d;
  always @(posedge clk) if (rst) b <= 1; else b <= a + 1;
  function [32:0] f(input [7:0] x); f = x + a ^ m[1]; endfunction
  reg [32:0] u0; always @(rare) u0 = rare + b;
  reg [32:0] u1; always @(cfg) u1 = cfg + never;
  reg [32:0] u2; always @(rare) if (rare[0]) u2 = b;
  reg [32:0] u3; always @(cfg) u3 = cfg + f(cfg);
  always @(posedge clk) never <= u0;
  always @(posedge clk) m[cnt[1:0]] <= u1;
  always @(posedge clk) keep <= u3 ^ b;
  wire [32:0] w0 = u2 + u0;
  wire [7:0] w1; assign w1 = m[cfg[1:0]];
  assign q = u2 ^ u3;
  assign q2 = m[cnt[1:0]];
endmodule
module top;
  reg clk, rst; reg [7:0] cfg, d; wire [32:0] q [0:1]; wire [7:0] q2 [0:1]; integer i;
  genvar g; generate for (g = 0; g < 2; g = g + 1) begin : u dut #(.P(g * 0)) x(clk, rst, cfg, d, q[g], q2[g]); end endgenerate
  initial begin
    clk = 0; rst = 1; cfg = 3; d = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    rst = 0;
    for (i = 0; i < 7; i = i + 1) begin #5 clk = 1;  #5 clk = 0; d = d + 3; end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    cfg = cfg + 1; cfg = cfg - 1;
    for (i = 0; i < 7; i = i + 1) begin #5 clk = 1;  #5 clk = 0; d = d + 3; end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    cfg = cfg + 1;
    for (i = 0; i < 7; i = i + 1) begin #5 clk = 1;  #5 clk = 0;  end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    d = 200;
    $finish;
  end
endmodule
