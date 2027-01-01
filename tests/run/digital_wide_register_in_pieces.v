//@ args: --run
// Registers of more than 64 bits that several blocks write, each its own bits, with cuts at any bit: by hand, by generate and by instances;
// each piece reads its neighbour's old value. And two blocks whose bits overlap (the last update of the text stands).
module bits #(parameter N = 1) (input clk, input rst, input [N-1:0] d, output reg [N-1:0] q);
  always @(posedge clk) if (rst) q <= 1; else q <= d;
endmodule
module chain #(parameter W = 96, N = 32) (input clk, input rst, output [W-1:0] q);
  genvar g;
  generate for (g = 0; g < W; g = g + N) begin : p
    bits #(.N(g + N > W ? W - g : N)) b(clk, rst, {q[(g + W - 1) % W], q[(g + N > W ? W : g + N) - 1 : g]} >> 1, q[(g + N > W ? W : g + N) - 1 : g]);
  end endgenerate
endmodule
module top;
  reg clk, rst; wire [64:0] a; wire [99:0] b; wire [191:0] c; reg [95:0] d; reg [191:0] l; reg [4095:0] h; reg [99:0] o; integer i;
  chain #(65, 7) ca(clk, rst, a); chain #(100, 32) cb(clk, rst, b); chain #(192, 31) cc(clk, rst, c);
  always @(posedge clk) if (rst) d[31:0] <= 1; else d[31:0] <= d[63:32] + 1;
  always @(posedge clk) if (rst) d[63:32] <= 2; else d[63:32] <= d[95:64] ^ d[31:0];
  always @(posedge clk) if (rst) d[95:64] <= 3; else d[95:64] <= d[31:0] + d[95:64];
  genvar g;
  generate for (g = 0; g < 6; g = g + 1) begin : w
    always @(posedge clk) if (rst) l[g*32 +: 32] <= g + 1; else l[g*32 +: 32] <= {l[g*32 +: 31], l[(g*32 + 191) % 192]} ^ {32{g == 0 && l[180]}};
  end endgenerate
  generate for (g = 0; g < 4; g = g + 1) begin : v
    always @(posedge clk) if (rst) h[g*1024 +: 1024] <= g + 1; else h[g*1024 +: 1024] <= {h[g*1024 +: 1019], h[(g*1024 + 4091) % 4096 +: 5]};
  end endgenerate
  always @(posedge clk) o[70:0] <= rst ? 0 : o[99:29] + 1;
  always @(posedge clk) o[99:70] <= rst ? 5 : o[29:0] + 3;
  initial begin
    clk = 0; rst = 1; repeat (2) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < 400; i = i + 1) begin #5 clk = 1; #5 clk = 0; if (i % 50 < 2) $display("%0d %h %h %h %h %h %h %h", i, a, b, c, d, l, h[4095:3000] ^ h[1100:5], o); end
    $finish;
  end
endmodule
