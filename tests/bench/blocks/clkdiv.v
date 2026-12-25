// clock tree: ripple and odd dividers, a latch-based clock gate, a glitch-free clock multiplexer, blocks on each clock
module icg (input clk, input en, input te, output gclk); reg q; always @(clk or en or te) if (!clk) q = en | te; assign gclk = clk & q; endmodule
module div2 (input clk, input rst_n, output reg q); always @(posedge clk or negedge rst_n) if (!rst_n) q <= 1'b0; else q <= ~q; endmodule
module div3 (input clk, input rst_n, output o); reg [1:0] c; reg a, b;
  always @(posedge clk or negedge rst_n) if (!rst_n) begin c <= 0; a <= 0; end else begin c <= c == 2 ? 0 : c + 1; a <= c == 1; end
  always @(negedge clk or negedge rst_n) if (!rst_n) b <= 0; else b <= a; assign o = a | b; endmodule
module clkmux (input a, input b, input s, input rst_n, output o); reg a1, a2, b1, b2;
  always @(posedge a or negedge rst_n) if (!rst_n) a1 <= 0; else a1 <= ~s & ~b2; always @(negedge a or negedge rst_n) if (!rst_n) a2 <= 0; else a2 <= a1;
  always @(posedge b or negedge rst_n) if (!rst_n) b1 <= 0; else b1 <= s & ~a2; always @(negedge b or negedge rst_n) if (!rst_n) b2 <= 0; else b2 <= b1;
  assign o = (a & a2) | (b & b2); endmodule
module cnt (input clk, input rst_n, output reg [31:0] q); always @(posedge clk or negedge rst_n) if (!rst_n) q <= 0; else q <= q * 5 + 1; endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire rst_n = ~rst; wire c2, c4, c8, c3, g, m; reg [7:0] k; wire [31:0] a, b, c, d, e;
  div2 d0 (clk, rst_n, c2); div2 d1 (c2, rst_n, c4); div2 d2 (c4, rst_n, c8); div3 d3 (clk, rst_n, c3);
  always @(posedge clk or negedge rst_n) if (!rst_n) k <= 0; else k <= k + 1;
  icg i0 (.clk(clk), .en(k[3] ^ k[1]), .te(1'b0), .gclk(g)); clkmux mx (.a(c2), .b(c3), .s(k[7]), .rst_n(rst_n), .o(m));
  cnt n0 (c4, rst_n, a); cnt n1 (c8, rst_n, b); cnt n2 (c3, rst_n, c); cnt n3 (g, rst_n, d); cnt n4 (m, rst_n, e);
  assign q = a ^ {b[15:0], b[31:16]} ^ c ^ {d[7:0], d[31:8]} ^ e;
endmodule
