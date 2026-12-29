//@ args: --run
// u3 keeps what `a` was when u2 changed. In a compiled program u2 and u3 were evaluated together and u3 compared the u2 it waits for with a u2 made
// anew: it followed `a`.
module dut(input clk, input rst, input [7:0] cfg, input [7:0] d, output [7:0] q, output [7:0] q2);
  parameter P = 0;
  reg [7:0] a, b; reg [7:0] c0; reg [7:0] never; reg [15:0] m [0:3];
  reg [3:0] rare; reg [7:0] cnt;
  always @(posedge clk) if (rst) begin cnt <= 0; rare <= 0; end else begin cnt <= cnt + 1; if (cnt[4:0] == 1) rare <= rare + 3; end
  always @(negedge clk) if (rst) a <= P + 5; else a <= {a, a[1] ^ a[0]};
  always @(posedge clk) if (rst) b <= 1; else b <= a ^ cnt;
  function [7:0] f(input [7:0] x); f = x + a ^ m[1]; endfunction
  reg [7:0] u0; always @(cnt[2]) begin u0 = b; if (d[0]) u0 = u0 + 1; end
  reg [7:0] u1; always @(cnt[2]) begin u1 = f(cnt); if (d[0]) u1 = u1 + 1; end
  reg [7:0] u2; always @(rare) u2 = a;
  reg [7:0] u3; always @(u2) u3 = a;
  always @(posedge clk) m[cnt[1:0]] <= u2;
  reg [7:0] keep; always @(negedge clk) keep <= u3 ^ a;
  wire [7:0] w0 = u2 & u1;
  wire [7:0] w1; assign w1 = w0 + cnt;
  assign q = u3;
  assign q2 = m[cnt[1:0]];
endmodule
module top;
  reg clk, rst; reg [7:0] cfg, d; wire [7:0] q [0:0]; wire [7:0] q2 [0:0]; integer i;
  genvar g; generate for (g = 0; g < 1; g = g + 1) begin : u dut #(.P(g*3)) x(clk, rst, cfg, d, q[g], q2[g]); end endgenerate
  initial begin
    clk = 0; rst = 1; #7 cfg = 3; d = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %b %b %b", $time, q[0], q[0], q2[0]);
    rst = 0;
    for (i = 0; i < 4; i = i + 1) begin #3 clk = 1; $display("%0t %b %b %b", $time, q[0], q[0], q2[0]); #3 clk = 0; $display("%0t %b %b %b", $time, q[0], q[0], q2[0]); end
    #1 $display("%0t %b %b %b", $time, q[0], q[0], q2[0]);
    
    $finish;
  end
endmodule
