//@ args: --run
// The registers of a clock that the design divides load an update later than those of the clock itself: they
// see the input that a bench writes at the same edge (tools/digital_fuzz.py --kind benches, seed 710103).
module dut(input clk, input rst, input [7:0] b, output reg [7:0] p);
  reg d; initial d = 0;
  always @(posedge clk) d <= ~d;
  always @(posedge d) if (rst) p <= 0; else p <= p + b;
endmodule
module top;
  reg clk, rst; reg [7:0] b; wire [7:0] p; integer n;
  dut u(.clk(clk), .rst(rst), .b(b), .p(p));
  always #5 clk = ~clk;
  initial begin clk = 0; rst = 1; repeat (2) @(negedge clk); rst = 0;
    for (n = 0; n < 40; n = n + 1) begin @(posedge clk); #6; end
    $display("%0t %h", $time, p); $finish; end
  initial b = 1;
  always @(posedge clk) b = b * 5 + 3;
endmodule
