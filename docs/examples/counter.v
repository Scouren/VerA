// A counter with an enable, and its test bench.
module counter #(parameter W = 4) (input clk, input rst, input en, output reg [W-1:0] q);
  always @(posedge clk or posedge rst)
    if (rst) q <= 0;
    else if (en) q <= q + 1;
endmodule

`ifndef SYNTHESIS
module bench;
  reg clk = 0, rst = 1, en = 1;
  wire [3:0] q;
  counter #(.W(4)) dut (clk, rst, en, q);
  always #5 clk = ~clk;
  initial begin
    $monitor("%4t  q = %d", $time, q);
    #12 rst = 0;
    #40 en = 0;
    #20 $finish;
  end
endmodule
`endif
