//@ args: --run
// Processes that wait for their delay (`a <= #2 ...`) are run late when their component leaves the kernels, with the time of
// their edge. What they wake is woken now: the time of a dump never goes back (IEEE 1364-2005 18.2.3).
module dut(input clk, input rst, input [7:0] cfg, input [7:0] d, output [7:0] q, output [7:0] q2);
  parameter P = 0;
  reg [7:0] a, b, never, keep; reg [15:0] m [0:3]; reg [3:0] rare; reg [7:0] cnt;
  always @(posedge clk) if (rst) begin cnt <= 0; rare <= 0; end
    else begin cnt <= cnt + 1; if (cnt[1:0] == 1) rare <= rare + 3; end
  always @(negedge clk) if (rst) a <= #2 P + 5; else a <= #2 a + d;
  always @(posedge clk) if (rst) b <= 1; else b <= a ^ cnt;
  function [7:0] f(input [7:0] x); f = x + a ^ m[1]; endfunction
  reg [7:0] u0; always @(cfg) begin u0 = a + b; if (d[0]) u0 = u0 + 1; end
  reg [7:0] u1; always @(cfg) u1 = {a[0], b[2:0]};
  reg [7:0] u2; always @(rare) u2 = rare + f(cfg);
  always @(posedge clk) never <= u0;
  integer k; initial for (k = 0; k < 4; k = k + 1) m[k] = k;
  always @(posedge clk) m[cnt[1:0]] <= u1;
  always @(posedge clk) keep <= u0 ^ a;
  wire [7:0] w0 = u0 + a;
  wire [7:0] w1; assign w1 = m[cfg[1:0]];
  assign q = u2;
  assign q2 = w1;
endmodule
module top; initial begin $dumpfile("digital_late_wakeups.vcd"); $dumpvars; end
  integer fd, at, past; reg [8*100:1] text;
  reg clk, rst; reg [7:0] cfg, d; wire [7:0] q [0:1]; wire [7:0] q2 [0:1]; integer i;
  genvar g; generate for (g = 0; g < 2; g = g + 1) begin : u dut #(.P(g * 3)) x(clk, rst, cfg, d, q[g], q2[g]); end endgenerate
  initial begin
    clk = 0; rst = 1; #7 cfg = 3; d = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    rst = 0;
    for (i = 0; i < 150; i = i + 1) begin #3 clk = 1;  #3 clk = 0;  end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    cfg = cfg + 1; #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    for (i = 0; i < 1; i = i + 1) begin #5 clk = 1;  #5 clk = 0;  end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    cfg = cfg + 1; cfg = cfg - 1;
    for (i = 0; i < 1; i = i + 1) begin #5 clk = 1;  #5 clk = 0; $display("%0t %b %b %b", $time, q[0], q[1], q2[0]); end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    cfg = cfg + 1; cfg = cfg - 1;
    for (i = 0; i < 70; i = i + 1) begin #5 clk = 1;  #5 clk = 0;  end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    
    for (i = 0; i < 1; i = i + 1) begin #3 clk = 1; d = d + 3; #3 clk = 0; d = d + 3; end
    #1 $display("%0t %b %b %b", $time, q[0], q[1], q2[0]);
    $dumpflush; fd = $fopen("digital_late_wakeups.vcd", "r"); past = 0;
    while ($fgets(text, fd)) if ($sscanf(text, "#%d", at) == 1) begin if (at < past) $display("the dump goes from %0d back to %0d", past, at); past = at; end
    $finish;
  end
endmodule
