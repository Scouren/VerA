// Gates with rise and fall delays of their own at a fine precision: many different times wait together.
`ifndef N
`define N 100
`endif
`timescale 1ns/10ps
module bit_slice #(parameter K = 0)(input a, b, c, sel, output y);
  localparam real R = 0.11 + 0.01 * (K % 7), F = 0.13 + 0.01 * (K % 5);
  wire na, w1, w2, w3, w4;
  not   #(R, F) i1(na, a);
  nand  #(R + 0.02, F) n1(w1, na, b, sel);
  nor   #(R, F + 0.03) n2(w2, a, c);
  xnor  #(R + 0.05, F + 0.04) x1(w3, w1, w2);
  assign #(R, F) w4 = sel ? w3 : (b ^ c);
  buf   #(R) b1(y, w4);
endmodule
module gates_mixed;
  reg [255:0] a, b; reg sel; integer n; reg [31:0] sum; genvar g;
  wire [255:0] y;
  generate for (g = 0; g < 256; g = g + 1) begin : u
    bit_slice #(g) s(a[g], b[g], a[(g + 1) % 256], sel, y[g]);
  end endgenerate
  initial begin
    a = 256'h1; b = 256'h9e3779b97f4a7c15; sel = 0; sum = 0;
    for (n = 0; n < `N; n = n + 1) begin
      #10 sum = {sum[30:0], sum[31]} ^ y[31:0] ^ y[255:224];
      a = {a[254:0], a[255] ^ a[253] ^ a[250] ^ a[245]} + b;
      b = {b[0], b[255:1]};
      sel = ~sel;
    end
    $display("%h", sum);
  end
endmodule
