`timescale 1ns/1ps
// a processor-like bus bench: read and write tasks, a memory loaded with $readmemh through the hierarchy, $random stimulus, $write of progress, an interrupt thread
module sram (input clk, input cs, input we, input [7:0] a, input [31:0] d, output reg [31:0] q); reg [31:0] mem [0:255]; always @(posedge clk) if (cs) begin if (we) mem[a] <= d; q <= mem[a]; end endmodule
module timer (input clk, input rst, output reg irq); reg [5:0] c; always @(posedge clk) if (rst) begin c <= 0; irq <= 0; end else begin c <= c + 1; irq <= &c; end endmodule
module top;
  reg clk = 0, rst = 1, cs = 0, we = 0; reg [7:0] a = 0; reg [31:0] d = 0, sum = 0, v; wire [31:0] q; wire irq; integer i, n, irqs = 0; reg [31:0] l = 1;
  always #5 clk = !clk; sram m (clk, cs, we, a, d, q); timer t (clk, rst, irq);
  task bus_write(input [7:0] ad, input [31:0] da); begin @(posedge clk); #1 cs = 1; we = 1; a = ad; d = da; @(posedge clk); #1 cs = 0; we = 0; end endtask
  task bus_read(input [7:0] ad, output [31:0] da); begin @(posedge clk); #1 cs = 1; we = 0; a = ad; @(posedge clk); #1 cs = 0; da = q; end endtask
  initial forever begin @(posedge irq); irqs = irqs + 1; end
  initial begin if (!$value$plusargs("n=%d", n)) n = 1000; for (i = 0; i < 256; i = i + 1) m.mem[i] = i * 32'h01010101; repeat (3) @(posedge clk); #1 rst = 0;
    for (i = 0; i < n / 4; i = i + 1) begin l = l * 32'd1664525 + 32'd1013904223; bus_write(l[15:8], l); bus_read(l[23:16], v); sum = {sum[30:0], sum[31]} ^ v; end
    $display("irqs %0d", irqs); $display("%h", sum); $finish; end
endmodule
