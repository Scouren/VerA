// 16 ripple-carry adders of 16 bits out of gates with unit delays: every net change is an event.
`ifndef N
`define N 100
`endif
`timescale 1ns/1ns
module fa(input a, b, c, output s, co);
  wire p, g, t;
  xor #1 x1(p, a, b); xor #1 x2(s, p, c);
  and #1 a1(g, a, b); and #1 a2(t, p, c);
  or  #1 o1(co, g, t);
endmodule
module add16(input [15:0] a, b, output [15:0] s);
  wire [16:0] c; genvar i;
  assign c[0] = 1'b0;
  generate for (i = 0; i < 16; i = i + 1) begin : k fa f(a[i], b[i], c[i], s[i], c[i+1]); end endgenerate
endmodule
module gates_unit;
  reg [31:0] r; integer n; reg [31:0] sum; genvar g;
  wire [255:0] all;
  generate for (g = 0; g < 16; g = g + 1) begin : u
    add16 d(r[15:0] ^ (16'd257 * g), r[31:16], all[16*g +: 16]);
  end endgenerate
  initial begin
    r = 32'h1; sum = 0;
    for (n = 0; n < `N; n = n + 1) begin
      #50 sum = {sum[30:0], sum[31]} ^ all[31:0] ^ all[255:224];
      r = {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]} * 32'd3;
    end
    $display("%h", sum);
  end
endmodule
