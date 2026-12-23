//@ args: --run
// f(s[31:16]) is evaluated by events, so s is; but s[63:48] leads to no event.
module r(input clk, input rst, input en, input [15:0] d, output reg [15:0] q); always @(posedge clk) if (rst) q <= 0; else if (en) q <= d; endmodule
module dut(input clk, input rst, output reg [31:0] sum);
  wire [63:0] s; wire [15:0] f, t; reg en;
  function [15:0] mix(input [15:0] a); mix = {a[7:0], a[15:8]} ^ (a * 3); endfunction
  assign s[15:0] = sum[15:0], t = s[31:16], f = mix(t);
  r a(clk, rst, en, s[15:0], s[31:16]); r b(clk, rst, en, f, s[47:32]); r c(clk, rst, en, s[47:32], s[63:48]);
  always @(posedge clk) if (rst) begin sum <= 1; en <= 0; end else begin en <= 1; sum <= {sum[30:0], sum[31]} + s[63:48]; end
endmodule
module top; reg clk, rst; wire [31:0] sum;
  dut u(clk, rst, sum);
  initial begin clk = 0; rst = 1; repeat (3) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    repeat (50) begin #5 clk = 1; #5 clk = 0; end
    $display("%h", sum); $finish; end
endmodule
