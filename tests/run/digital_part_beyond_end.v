//@ args: --run
// A part written with = partly outside its variable: the bits inside are written all the same (lanes left them as they were).
module dut(input clk, input rst, input [7:0] d, output [7:0] q);
  reg [7:0] r, c0; reg [2:0] at;
  always @* begin c0 = 8'd1; c0[at +: 3] = r[2:0] | d; end
  always @(negedge clk) if (rst) begin r <= 1; at <= 3; end else begin r <= r + 9 + c0; at <= at + 1; end
  assign q = c0 ^ r;
endmodule
module top; reg clk, rst; reg [7:0] d; wire [7:0] q; integer i; dut u(clk, rst, d, q);
  initial begin clk = 1; rst = 1; d = 5; repeat (2) begin #5 clk = 0; #5 clk = 1; end rst = 0;
    for (i = 0; i < 24; i = i + 1) begin #5 clk = 0; #5 clk = 1; $display("%0d %b", i, q); end $finish; end
endmodule
