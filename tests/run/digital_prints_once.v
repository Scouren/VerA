//@ args: --run
// Something outside a kernel writes with = what a clocked process that prints writes with <=. The kernel then gives the cycle back
// that is still to come: what was printed in it stays printed once.
module dut(input clk, input rst, input [31:0] a, output [31:0] q);
  reg [31:0] s, u;
  always @(negedge clk) if (rst) s <= 1; else s <= s ^ 3;
  always @(posedge clk) if (rst) u <= 5; else u <= a;
  assign q = s ^ u;
endmodule
module by_a_thread(input clk, input rst, output reg done);
  reg [31:0] a = 0; integer n = 0; wire [31:0] q;
  dut u(clk, rst, a, q);
  initial begin done = 0; @(negedge rst); repeat (40) begin @(negedge clk); a = n; n = n + 1; end done = 1; end
  always @(negedge clk) begin if (n % 5 == 1) $display("%0t thread %h", $time, q); a <= q; end
endmodule
module top;
  reg clk = 0, rst = 1; wire done;
  always #5 clk = ~clk;
  by_a_thread t(clk, rst, done);
  initial begin repeat (4) @(posedge clk); rst = 0; repeat (45) @(posedge clk); $finish; end
endmodule
