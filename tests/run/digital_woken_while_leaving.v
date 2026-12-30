//@ args: --run --std=1364-2005
// `always @(cfg)` runs when cfg changes, also when that makes a component leave its kernel whose update still waits
// for its delay: the logic then goes back to its older inputs for a moment, and the change stays to be told of.
module dut(input clk, input cfg, input d, output [3:0] q);
  reg [3:0] a, b, u3;
  always @(negedge clk) a <= #2 d;
  always @(posedge clk) b <= a;
  always @(cfg) u3 = a;
  assign q = u3;
endmodule
module top;
  reg clk, cfg, d; wire [3:0] q [0:4]; integer i;
  genvar g; generate for (g = 0; g < 5; g = g + 1) begin : u dut x(clk, cfg, d, q[g]); end endgenerate
  initial begin
    clk = 0; cfg = 0; d = 1;
    for (i = 0; i < 70; i = i + 1) begin #3 clk = 1; #3 clk = 0; end
    #1 $display("%0t %b %b", $time, q[4], u[4].x.a);
    cfg = 1;
    #1 $display("%0t %b %b", $time, q[4], u[4].x.a);
    #20 $display("%0t %b %b", $time, q[4], u[4].x.a);
    $finish;
  end
endmodule
