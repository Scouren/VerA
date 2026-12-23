//@ args: --run
// Part of the net `s` leads to a function, which is evaluated by events; the rest of it does not:
// a compiled program read that rest stale.
module r(input clk, input rst, input en, input [15:0] d, output reg [15:0] q); always @(posedge clk) if (rst) q <= 0; else if (en) q <= d; endmodule
module dut(input clk, input rst, output reg [31:0] sum);
  wire [15:0] s [0:3]; wire [15:0] f, t; reg en;
  function [15:0] mix(input [15:0] a); mix = {a[7:0], a[15:8]} ^ (a * 3); endfunction
  assign s[0] = sum[15:0], t = s[1], f = mix(t);
  r a(clk, rst, en, s[0], s[1]); r b(clk, rst, en, f, s[2]); r c(clk, rst, en, s[2], s[3]);
  always @(posedge clk) if (rst) begin sum <= 1; en <= 0; end else begin en <= 1; sum <= {sum[30:0], sum[31]} + s[3]; end
endmodule
module top; reg clk, rst; wire [31:0] sum;
  dut u(clk, rst, sum);
  initial begin clk = 0; rst = 1; repeat (3) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    repeat (50) begin #5 clk = 1; #5 clk = 0; end
    $display("%h", sum); $finish; end
endmodule
