//@ args: --run --std=1364-2005
// A clocked block of the bench whose variable a thread waits for, beside a register of the design that another one waits for: the
// program runs the two threads in the order of --run (include/vams/dig/step_order.h; both orders are legal, 11.4.2).
module dut(input clk, output reg [3:0] q);
  initial q = 0;
  always @(posedge clk) q <= q + 1;
endmodule
module top;
  reg clk = 0; reg [3:0] p = 0; wire [3:0] q; reg [31:0] c = 0; integer n = 0;
  dut d(clk, q);
  always #5 clk = ~clk;
  always @(posedge clk) p <= p + 3;
  initial forever @(p) c = c * 3 + p + q;
  initial forever @(q) c = c * 5 + q + p;
  always @(negedge clk) begin n = n + 1; if (n % 100 == 0) $display("%0t %h", $time, c); if (n == 1000) $finish; end
endmodule
