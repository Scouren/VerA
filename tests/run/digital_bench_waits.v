//@ args: --run
// A bench that waits for outputs of the design: @(posedge irq), @(negedge irq), wait (irq).
module timer (input clk, input rst, output reg irq, output reg [7:0] c); always @(posedge clk) if (rst) begin c <= 0; irq <= 0; end else begin c <= c + 1; irq <= c[2:0] == 5; end endmodule
module top;
  reg clk = 0, rst = 1; wire irq; wire [7:0] c; integer irqs = 0, n = 0, i; reg [31:0] sum = 0;
  always #5 clk = !clk; timer t (clk, rst, irq, c);
  initial forever begin @(posedge irq); irqs = irqs + 1; sum = {sum[30:0], sum[31]} ^ c; @(negedge irq) sum = sum + irqs; end
  initial begin repeat (3) @(posedge clk); #1 rst = 0; for (i = 0; i < 40; i = i + 1) begin wait (irq); n = n + 1; @(posedge clk); wait (!irq) n = n + 3; if (i % 8 == 0) $display("%0t %0d %0d %h", $time, irqs, n, sum); end
    #1 $display("%0t irqs %0d %0d %h", $time, irqs, n, sum); $finish; end
endmodule
