//@ args: --run
// The logic makes a clock that wakes only a process beside the kernels, right after a write of the bench.
module top;
  reg c0, rst, g_en; reg r22; reg [15:0] r21; reg [1:0] w1; reg [3:0] w3; reg [3:0] n;
  reg [7:0] r10; reg [3:0] w0; always @* w0 = r22 ** r10;
  wire gck = c0 & g_en;
  always @(posedge c0) casez (w1) w3[5 +: 3]: begin end endcase
  always @(posedge gck or posedge rst) if (rst) n <= 1; else begin {r21, r22} <= w1; n <= n + 1; end
  initial begin #10 c0 = 0; forever #10 c0 = ~c0; end
  initial begin #5; rst = 1; #6 $display("%b", n); #22; rst = 0; #9 $display("%b %b %d", r21, r22, n); #20 $display("%b %b %d", r21, r22, n); $finish; end
endmodule
