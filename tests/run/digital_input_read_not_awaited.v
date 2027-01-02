//@ args: --run
// A block reads `d` and waits for `cfg` alone. A bench that writes both just before a loop, in which the compiled program has the
// design's clocked blocks beside the bench's statements: the block goes by the new `d`. (The program took the old one.)
module dut(input clk, input [7:0] cfg, input [7:0] d, output [7:0] q);
  reg [7:0] n, kept;
  initial n = 0;
  always @(posedge clk) n <= n + 1;
  always @(cfg) kept = d;
  assign q = kept ^ n;
endmodule
module top;
  reg clk; reg [7:0] cfg, d; wire [7:0] q; integer i;
  dut u(clk, cfg, d, q);
  initial begin
    clk = 0; cfg = 0; d = 0;
    #1 cfg = 1;
    for (i = 0; i < 64; i = i + 1) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %h", $time, q);               // n = 40, kept = 00
    d = 8'h0f; cfg = 2;
    for (i = 0; i < 64; i = i + 1) begin #5 clk = 1; #5 clk = 0; if (i == 32) cfg = 3; end
    #1 $display("%0t %h", $time, q);               // n = 80, kept = 0f
    d = 8'h33;
    for (i = 0; i < 64; i = i + 1) begin #5 clk = 1; #5 clk = 0; if (i == 70) cfg = 4; end
    #1 $display("%0t %h", $time, q);               // n = c0, kept = 0f still: nobody has changed cfg
  end
endmodule
