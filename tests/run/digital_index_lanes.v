//@ args: --run
// Memories and vectors that lanes write and read by signed indices, some out of range, some with bounds below 0:
// one scatter and one gather of 32-bit element numbers for all lanes of a tile.
module m #(parameter S = 1)(input clk, input rst, output reg [31:0] sum);
  integer i, k; reg signed [7:0] j; reg [31:0] rf [0:63]; reg [15:0] low [-20:19]; reg [22:-9] v; reg [31:0] s;
  always @(posedge clk)
    if (rst) begin i <= S; j <= -S; sum <= S; s <= 32'h1234567 * S; v <= 0;
      for (k = 0; k < 64; k = k + 1) rf[k] <= k; for (k = -20; k < 20; k = k + 1) low[k] <= k; end
    else begin
      s <= {s[30:0], s[31] ^ s[21] ^ s[1] ^ s[0]};
      i <= $signed(s[12:0]) >>> 6;
      j <= s[7:0];
      if (i >= 0 && i < 64) rf[i] <= sum ^ s;
      rf[i ^ 5] <= s + S;
      low[j] <= s[31:16];
      v[j] <= s[3];
      if (j >= 0 && j < 64) sum <= sum + rf[j];
      if (i >= -20 && i < 20) sum <= {sum[30:0], sum[31]} ^ low[i];
      if (j >= -9 && j <= 22) sum[9:0] <= v[9:0] ^ v[j];
    end
endmodule
module top;
  parameter N = 40;
  reg clk, rst; wire [31:0] q [0:N-1]; reg [31:0] all; genvar g; integer k;
  generate for (g = 0; g < N; g = g + 1) begin : u m #(g + 1) x(clk, rst, q[g]); end endgenerate
  initial begin
    clk = 0; rst = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    repeat (3000) begin #5 clk = 1; #5 clk = 0; end
    all = 0;
    for (k = 0; k < N; k = k + 1) all = {all[30:0], all[31]} ^ q[k];
    $display("%h %h %h", all, q[0], q[N-1]);
    $finish;
  end
endmodule
