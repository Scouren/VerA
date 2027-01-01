//@ args: --run
// Memories whose words are 3, 4, 5 and 7 times 64 bits: a word follows the one before it without a gap
// (LLVM would leave one behind an integer of 192 bits), for who reads, writes and initialises them.
module store #(parameter W = 130) (input clk, input [2:0] at, input [63:0] d, output reg [W-1:0] q);
  reg [W-1:0] m[0:7];
  integer i;
  initial begin q = 0; for (i = 0; i < 8; i = i + 1) m[i] = {W{1'b1}} / (i + 3); end
  always @(posedge clk) begin
    q <= (m[at] + q) ^ m[~at];
    if (d[0]) m[d[3:1]] <= {q[W-2:0], ^d} + d;
  end
endmodule
module top;
  reg clk = 0;
  reg [2:0] at = 0;
  reg [63:0] d = 64'h9e3779b97f4a7c15;
  wire [128:0] a; wire [191:0] b; wire [255:0] c; wire [319:0] e; wire [399:0] f;
  integer t;
  store #(129) s1(clk, at, d, a);
  store #(192) s2(clk, at, d, b);
  store #(256) s3(clk, at, d, c);
  store #(320) s4(clk, at, d, e);
  store #(400) s5(clk, at, d, f);
  initial begin
    for (t = 0; t < 40; t = t + 1) begin
      #1 clk = 1; #1 clk = 0;
      at = d[9:7]; d = {d[62:0], d[63] ^ d[13]} + t;
      if (t % 13 == 12) $display("%h\n%h\n%h\n%h\n%h", a, b, c, e, f);
    end
    $finish;
  end
endmodule
