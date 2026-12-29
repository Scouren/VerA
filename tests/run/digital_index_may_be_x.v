//@ args: --run --std=1364-2005
// An index in which an x turns up on the way and is gone at the end (0 & x is 0, 5.1.10) names a bit, an element or a word like
// any other; only one that is x in the end writes nothing (5.2.2). The fast form of a kernel keeps one flag for "some bit may be unknown".
module dut(input clk, input [2:0] sel, input b, output reg [7:0] q, output [7:0] m0, output reg [7:0] own);
  wire w = b & (b / sel[0] * 3'd3);          // sel[0] 0: 0 & x
  wire [1:0] x = {1'b0, b / sel[0]};         // ... and one that stays x
  reg [7:0] mem [0:31]; reg [7:0] few [0:1];
  integer i;
  initial begin q = 0; own = 0; few[0] = 0; few[1] = 0; for (i = 0; i < 32; i = i + 1) mem[i] = 0; end
  assign m0 = mem[0];
  always @(posedge clk) begin
    q[w] <= sel[1];
    q[x + 4] <= 1;
    mem[w] <= mem[w] + 1;
    few[w] = few[w] + 1;
    own <= few[0] + few[1];
  end
endmodule
module tb;
  reg clk = 0, b = 0; reg [2:0] sel = 1;
  wire [7:0] q, m0, own;
  integer k;
  dut d(clk, sel, b, q, m0, own);
  initial begin
    for (k = 1; k <= 60; k = k + 1) begin
      #4 sel = k; #1 clk = 1; #5 clk = 0;
      if (k % 10 == 5 || k < 5) $display("%0d %b %0d %0d", k, q, m0, own);
    end
    $finish;
  end
endmodule
