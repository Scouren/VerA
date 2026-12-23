//@ args: --run
// A memory that another process reads later in the cycle is written behind a branch: the write waits, and the
// compiler must find where, also when the branch is not taken (tools/digital_fuzz.py --kind clocks, seed 731032).
module cell_t(input clk, input rst, input [7:0] d, output [79:0] q);
  reg [15:0] m [0:31]; reg [79:0] a; reg signed [64:0] b; integer i;
  wire [4:0] w = {4{a[20] !== b}} ^ d;
  assign q = a ^ b;
  always @(posedge clk) if (rst) begin a <= 80'h123456789abcdef; for (i = 0; i < 32; i = i + 1) m[i] <= i * 77; end
    else begin a <= {a[78:0], a[79] ^ d[0]} + b; if (a[17:3] + m[w] > 700) m[7] <= m[7] + a[31:16] % 77; end
  always @(negedge clk or posedge rst) if (rst) b <= 72'h77; else begin b <= {b[63:0], b[64]} ^ (d * m[5]) ^ m[7]; case (w - d) 5'd3, w[d[2:0]]: b <= b + 1; endcase end
endmodule
module top;
  reg clk, rst; reg [7:0] d; wire [79:0] q; integer k;
  cell_t u(clk, rst, d, q);
  initial begin
    clk = 0; rst = 1; d = 0;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (k = 0; k < 500; k = k + 1) begin d = d * 5 + 3; #5 clk = 1; #5 clk = 0; end
    $display("%h", q);
    $finish;
  end
endmodule
