//@ args: --run --std=1364-2005
// The exclusive or of many bits of a word is one count of bits in a program (src/backend/parity.cpp): bits taken twice, inverted, of several
// words, with constants and flags between; `bad` counts what differs from the reduction of the masked word.
module mix (input clk, input rst, output reg [31:0] bad, output reg [31:0] sum);
  reg [63:0] l;  reg [11:0] p;  reg [11:0] want;  integer i;
  wire [63:0] a = {l[31:0], l[63:32]};  wire [31:0] b = l[40:9];  wire [16:0] c = l[63:47];  wire [7:0] d = l[12:5];  wire f = l[17] & l[3];
  always @* begin
    p[0] = a[49] ^ a[0] ^ ~a[26] ^ a[29] ^ f ^ a[57];
    p[1] = (a[44] ? 1'b0 : 1'b1) ^ a[52] ^ a[63] ^ a[39] ^ a[63] ^ a[0] ^ c[16] ^ (c[14] ? 1'b0 : 1'b1) ^ c[1] ^ d[5] ^ d[7] ^ a[20] ^ a[15] ^ c[7] ^ a[54] ^ ~c[9] ^ a[28] ^ a[16] ^ c[5] ^ (a[12] ? 1'b0 : 1'b1) ^ c[16] ^ c[3] ^ a[46] ^ a[4] ^ c[5] ^ ~d[5] ^ (c[8] ? 1'b0 : 1'b1) ^ c[0] ^ a[42] ^ d[2] ^ (d[2] ? 1'b0 : 1'b1) ^ a[23] ^ c[16] ^ (c[15] == 1'b0) ^ c[16] ^ c[6] ^ (d[7] ? 1'b0 : 1'b1) ^ c[0] ^ d[3] ^ c[10] ^ c[8] ^ ~a[21] ^ a[62] ^ c[6] ^ c[4] ^ a[29] ^ a[54] ^ c[6] ^ c[7] ^ c[0] ^ a[63] ^ d[1] ^ c[1] ^ a[63] ^ c[1] ^ (a[63] == 1'b0) ^ a[29] ^ a[2] ^ a[63] ^ d[5] ^ c[13] ^ a[45] ^ ~c[9] ^ ~c[9] ^ c[9] ^ (a[47] ? 1'b0 : 1'b1) ^ (a[32] ? 1'b0 : 1'b1) ^ a[51] ^ c[9];
    if (c[2] ^ c[15] ^ c[6] ^ (c[14] ? 1'b0 : 1'b1)) p[2] = 1'b1; else p[2] = 1'b0;
    p[3] = d[7];
    p[3] = p[3] ^ b[4];
    p[3] = p[3] ^ b[15];
    p[3] = p[3] ^ b[28];
    p[3] = p[3] ^ b[6];
    p[3] = p[3] ^ b[31];
    p[3] = p[3] ^ b[25];
    p[3] = p[3] ^ b[14];
    p[3] = p[3] ^ b[20];
    p[3] = p[3] ^ b[21];
    p[3] = p[3] ^ (b[31] ? 1'b0 : 1'b1);
    p[3] = p[3] ^ d[7];
    p[3] = p[3] ^ d[4];
    p[3] = p[3] ^ d[0];
    p[3] = p[3] ^ b[0];
    p[3] = p[3] ^ b[8];
    p[3] = p[3] ^ d[0];
    p[3] = p[3] ^ b[6];
    p[3] = p[3] ^ b[4];
    p[3] = p[3] ^ d[6];
    p[3] = p[3] ^ d[1];
    p[3] = p[3] ^ d[7];
    p[3] = p[3] ^ b[28];
    p[3] = p[3] ^ b[31];
    p[3] = p[3] ^ b[3];
    p[3] = p[3] ^ b[22];
    p[3] = p[3] ^ d[7];
    p[3] = p[3] ^ 1'b1;
    p[3] = p[3] ^ d[6];
    p[3] = p[3] ^ ~d[5];
    p[3] = p[3] ^ b[11];
    p[3] = p[3] ^ d[7];
    p[3] = p[3] ^ b[31];
    p[3] = p[3] ^ b[25];
    p[3] = p[3] ^ ~b[18];
    p[3] = p[3] ^ (b[13] == 1'b0);
    p[3] = p[3] ^ b[28];
    p[3] = p[3] ^ b[16];
    p[3] = p[3] ^ d[0];
    p[3] = p[3] ^ d[1];
    p[3] = p[3] ^ b[5];
    p[3] = p[3] ^ d[5];
    p[3] = p[3] ^ b[30];
    p[3] = p[3] ^ d[4];
    p[3] = p[3] ^ b[2];
    p[3] = p[3] ^ b[19];
    p[3] = p[3] ^ (d[6] == 1'b0);
    p[3] = p[3] ^ b[5];
    p[4] = c[2] ^ (d[7] == 1'b0) ^ c[16] ^ d[1] ^ (d[5] == 1'b0) ^ d[1] ^ d[4] ^ c[3] ^ d[7] ^ d[0] ^ d[5] ^ c[9] ^ d[3] ^ d[6] ^ c[14] ^ c[10] ^ c[16] ^ d[2] ^ d[3] ^ d[4] ^ d[6] ^ c[14] ^ (c[11] == 1'b0) ^ d[7] ^ d[6] ^ d[5];
    p[5] = 1'b1 ^ c[14] ^ c[5] ^ ~c[16] ^ c[4];
    if (1'b1 ^ d[0] ^ d[1] ^ d[1] ^ f ^ d[7] ^ d[0]) p[6] = 1'b1; else p[6] = 1'b0;
    p[7] = c[6];
    p[7] = p[7] ^ c[0];
    p[7] = p[7] ^ c[6];
    p[7] = p[7] ^ c[12];
    p[7] = p[7] ^ c[12];
    p[7] = p[7] ^ c[10];
    p[8] = d[7] ^ (d[2] == 1'b0) ^ ~d[0] ^ d[2] ^ ~d[6];
    p[9] = a[8] ^ a[50] ^ a[63] ^ ~a[63] ^ b[11] ^ a[25] ^ ~a[5] ^ a[4] ^ b[3] ^ a[9] ^ a[12];
    if (c[6] ^ c[12] ^ ~c[9] ^ c[8] ^ (c[3] == 1'b0)) p[10] = 1'b1; else p[10] = 1'b0;
    p[11] = c[3];
    p[11] = p[11] ^ c[10];
    p[11] = p[11] ^ (c[2] ? 1'b0 : 1'b1);
    p[11] = p[11] ^ c[0];
    p[11] = p[11] ^ c[10];
    p[11] = p[11] ^ c[13];
  end
  always @* begin
    want[0] = ^(a & 64'h202000024000001) ^ f ^ 1'b1;
    want[1] = ^(a & 64'h4018f48110b19015) ^ ^(c & 17'he65b) ^ ^(d & 8'h2a) ^ 1'b1;
    want[2] = ^(c & 17'hc044) ^ 1'b1;
    want[3] = ^(b & 32'h507de90d) ^ ^(d & 8'hc1) ^ 1'b0;
    want[4] = ^(d & 8'he5) ^ ^(c & 17'he0c) ^ 1'b1;
    want[5] = ^(c & 17'h14030) ^ 1'b0;
    want[6] = ^(d & 8'h80) ^ f ^ 1'b1;
    want[7] = ^(c & 17'h401) ^ 1'b0;
    want[8] = ^(d & 8'hc1) ^ 1'b1;
    want[9] = ^(b & 32'h808) ^ ^(a & 64'h4000002001330) ^ 1'b0;
    want[10] = ^(c & 17'h1348) ^ 1'b0;
    want[11] = ^(c & 17'h200d) ^ 1'b1;
  end
  always @(posedge clk)
    if (rst) begin l <= 64'hD1CE_0000_1357_2468; bad <= 0; sum <= 0; end
    else begin
      l <= {l[62:0], 1'b0} ^ (l[63] ? 64'h42F0E1EBA9EA3693 : 64'd0);
      if (p != want) bad <= bad + 1;
      sum <= {sum[30:0], sum[31]} ^ p;
    end
endmodule

module top;
  reg clk, rst;  wire [31:0] bad, sum;
  mix u (.clk(clk), .rst(rst), .bad(bad), .sum(sum));
  initial begin clk = 0; rst = 1; #12 rst = 0; #20000 $display("%0d differ, %h", bad, sum); $finish; end
  always #5 clk = ~clk;
endmodule
