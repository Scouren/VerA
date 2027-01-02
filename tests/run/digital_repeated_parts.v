//@ args: --run
// One byte or half-word in several places of a word, which is then combined with itself shifted: LLVM did not come back from
// some of these distances (src/backend/llvm_unit.h joinedParts). Each with a register of its own: shared words it leaves alone.
// A clock that a module makes itself keeps it out of the lanes.
module narrow #(parameter K = 1, C = 27) (input clk, input [7:0] d, output reg [3:0] q);
  reg [7:0] a, b, c, e; reg half = 0;
  wire [31:0] w = {a, a, a, a}, r = {4{b}}, m = {c, e, e, c};
  always @(posedge clk) begin
    a <= {a[6:0], a[7] ^ a[5]} ^ d; b <= b + d; c <= c ^ d; half <= ~half;
    q <= {(((w << K) | w) >> C) != 0, (((r << K) ^ r) >> C) != 0, (((m << K) + m) >> C) != 0, ^((w << K) ^ w)};
  end
  always @(posedge half) e <= e - d;
  initial begin a = K; b = C; c = K ^ C; e = ~K; end
endmodule
module wide #(parameter K = 1, C = 56) (input clk, input [7:0] d, output reg [2:0] q);
  reg [15:0] a, b, c, e;
  wire [63:0] w = {a, a, a, a}, r = {4{b}}, m = {c, e, e, c};
  always @(posedge clk) begin
    a <= {a[11:0], a[15:12]} + d; b <= b + {d, d}; c <= c ^ {d, d}; e <= e - d;
    q <= {(((w << K) | w) >> C) != 0, (((r << K) ^ r) >> C) != 0, (((m >> K) | m) >> C) != 0};
  end
  initial begin a = K; b = C; c = K ^ C; e = ~K; end
endmodule
module top;
  reg clk = 0; reg [7:0] d = 3, byte0 = 1; reg [31:0] sum = 0;
  wire [3:0] n [0:31]; wire [2:0] x [0:31];
  genvar g;
  generate for (g = 1; g < 32; g = g + 1) begin : u
    narrow #(g, g == 19 || g == 22 ? 24 : 27) a(clk, d, n[g]);
    wide #(2 * g + 1, g % 2 ? 56 : 52) b(clk, d, x[g]);
  end endgenerate
  integer i, j;
  initial begin
    for (i = 0; i < 200; i = i + 1) begin
      #5 clk = 1; #5 clk = 0; d = d * 5 + 1; byte0 = byte0 + d;
      for (j = 1; j < 32; j = j + 1) sum = {sum[27:0], sum[31:28]} ^ {n[j], 1'b0, x[j]};
      sum = sum + (((({byte0, byte0, byte0, byte0} << 20) ^ {byte0, byte0, byte0, byte0}) >> 27) != 0);
      if (i % 50 == 49) $display("%h", sum);
    end
    $finish;
  end
endmodule
