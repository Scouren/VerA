//@ args: --run --std=1364-2005
// Of a clocked block that nobody sees anything of, variables of its own remain (the arguments of a task that is written out): a kernel
// without a register. The compiler crashed.
module dut(input clk, input [7:0] a, input en, output reg [7:0] q);
  reg [7:0] unseen;
  task keep(input [7:0] x, input y); if (y) unseen <= x; else unseen <= q; endtask
  initial q = 0;
  always @(posedge clk) keep(a ^ q, a[1] & en);
  always @(posedge clk) if (en) q <= q + (a ^ 8'h5a);
endmodule
module top;
  reg clk = 0; reg [7:0] a = 1; wire [7:0] q; integer k;
  dut d(clk, a, k[0], q);
  initial begin
    for (k = 0; k < 40; k = k + 1) begin #5 clk = 1; #5 clk = 0; a = a * 3; end
    $display("%h", q);
    $finish;
  end
endmodule
