//@ args: --run
// A change of cfg and back within one time step wakes the block that waits for it (IEEE 1364-2005 9.7.2): u0 takes the new `cnt`. The kernels compare
// cfg with what it was when the logic last settled, and saw nothing.
module dut(input clk, input rst, input [7:0] cfg, output [7:0] q);
  reg [7:0] cnt, b;
  always @(posedge clk) if (rst) cnt <= 0; else cnt <= cnt + 1;
  always @(negedge clk) if (rst) b <= 1; else b <= b ^ cnt;
  reg [7:0] u0; always @(cfg) u0 = cnt;
  assign q = b ^ u0;
endmodule
module top;
  reg clk, rst; reg [7:0] cfg; wire [7:0] q; integer i;
  dut u(clk, rst, cfg, q);
  initial begin
    clk = 0; rst = 1; cfg = 3;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %b", $time, q);
    rst = 0;
    for (i = 0; i < 70; i = i + 1) begin #3 clk = 1; #3 clk = 0; end
    #1 $display("%0t %b", $time, q);
    cfg = cfg + 1; cfg = cfg - 1;
    for (i = 0; i < 9; i = i + 1) begin #3 clk = 1; #3 clk = 0; end
    #1 $display("%0t %b", $time, q);
    for (i = 0; i < 9; i = i + 1) begin #3 clk = 1; cfg = cfg + 1; cfg = cfg - 1; #3 clk = 0; end
    #1 $display("%0t %b", $time, q);
    $finish;
  end
endmodule
