// image pipeline: two line buffers, a 3x3 window, Gaussian and Sobel filters, a threshold with hysteresis, a histogram
module line_buffer #(parameter W = 8, parameter N = 128) (input clk, input en, input [W-1:0] d, output reg [W-1:0] q);
  reg [W-1:0] mem [0:N-1];  reg [$clog2(N)-1:0] p;  integer i;
  initial begin p = 0; q = 0; for (i = 0; i < N; i = i + 1) mem[i] = 0; end
  always @(posedge clk) if (en) begin q <= mem[p]; mem[p] <= d; p <= p == N - 1 ? 0 : p + 1; end
endmodule
module window3 #(parameter W = 8, parameter N = 128) (input clk, input en, input [W-1:0] d, output reg [9*W-1:0] w);
  wire [W-1:0] l1, l2;
  line_buffer #(W, N) b1 (clk, en, d, l1);
  line_buffer #(W, N) b2 (clk, en, l1, l2);
  initial w = 0;
  reg [W-1:0] d1;  initial d1 = 0;
  always @(posedge clk) if (en) begin
    d1 <= d;
    w <= {w[8*W-1:6*W], l2, w[5*W-1:3*W], l1, w[2*W-1:0], d1};
  end
endmodule
module gauss (input clk, input en, input [71:0] w, output reg [7:0] q);
  function [11:0] px(input integer i); px = {4'd0, w[8*i +: 8]}; endfunction
  reg [11:0] s;  initial q = 0;
  always @(posedge clk) if (en) begin
    s = px(0) + (px(1) << 1) + px(2) + (px(3) << 1) + (px(4) << 2) + (px(5) << 1) + px(6) + (px(7) << 1) + px(8);
    q <= s[11:4];
  end
endmodule
module sobel_core (input clk, input en, input [71:0] w, output reg [10:0] mag, output reg dir);
  wire [7:0] p [0:8];  genvar g;
  generate for (g = 0; g < 9; g = g + 1) assign p[g] = w[8*g +: 8]; endgenerate
  reg signed [10:0] gx, gy;  initial begin gx = 0; gy = 0; mag = 0; dir = 0; end
  wire [10:0] ax = gx < 0 ? -gx : gx, ay = gy < 0 ? -gy : gy;
  always @(posedge clk) if (en) begin
    gx <= $signed({3'b0, p[0]}) + $signed({2'b0, p[3], 1'b0}) + $signed({3'b0, p[6]}) - $signed({3'b0, p[2]}) - $signed({2'b0, p[5], 1'b0}) - $signed({3'b0, p[8]});
    gy <= $signed({3'b0, p[0]}) + $signed({2'b0, p[1], 1'b0}) + $signed({3'b0, p[2]}) - $signed({3'b0, p[6]}) - $signed({2'b0, p[7], 1'b0}) - $signed({3'b0, p[8]});
    mag <= ax + ay;  dir <= ax > ay;
  end
endmodule
module histogram (input clk, input rst, input en, input [7:0] v, input swap, input [4:0] ra, output reg [15:0] rd);
  reg [15:0] bin [0:63];  reg bank;  integer i;
  initial rd = 0;
  initial for (i = 0; i < 64; i = i + 1) bin[i] = 0;
  always @(posedge clk) begin
    if (rst) bank <= 0; else if (swap) bank <= ~bank;
    if (en) bin[{bank, v[7:3]}] <= bin[{bank, v[7:3]}] + 1;
    rd <= bin[{~bank, ra}];
  end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [13:0] n;  reg [31:0] l, sum;  wire [71:0] w1, w2;  wire [7:0] sm;  wire [10:0] mag;  wire dir;  reg edge_q;  wire [15:0] hist;
  wire en = l[2:0] != 0;                                 // the camera's valid
  wire [6:0] x = n[6:0], y = n[13:7];
  wire [7:0] pix = ((x - 64) * (x - 64) + (y - 64) * (y - 64) < 900 ? 8'd200 : {1'b0, x}) + {5'd0, l[10:8]};
  window3 u1 (clk, en, pix, w1);
  gauss u2 (clk, en, w1, sm);
  window3 u3 (clk, en, sm, w2);
  sobel_core u4 (clk, en, w2, mag, dir);
  histogram u5 (clk, rst, en, mag[10:3], en && n == 0, x[4:0], hist);
  always @(posedge clk)
    if (rst) begin n <= 0; l <= 32'h1357; sum <= 0; edge_q <= 0; end
    else begin
      l <= {l[30:0], l[31] ^ l[21] ^ l[1] ^ l[0]};
      if (en) begin
        n <= n + 1;
        edge_q <= mag > (edge_q ? 11'd60 : 11'd100);
        sum <= {sum[30:0], sum[31]} ^ {edge_q, dir, 3'd0, mag, hist};
      end
    end
  assign q = sum;
endmodule
