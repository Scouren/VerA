// video: timing generator, a text layer out of character and font memories, two sprites, a palette, a running sum of the pixels
module vga_timing #(parameter HA = 640, HF = 16, HS = 96, HB = 48, VA = 480, VF = 10, VS = 2, VB = 33) (
  input clk, input rst, input ce, output reg [9:0] x, output reg [9:0] y, output reg hsync, output reg vsync, output de, output frame);
  localparam HT = HA + HF + HS + HB, VT = VA + VF + VS + VB;
  assign de = x < HA && y < VA;
  assign frame = ce && x == 0 && y == VA;
  always @(posedge clk)
    if (rst) begin x <= 0; y <= 0; hsync <= 1; vsync <= 1; end
    else if (ce) begin
      if (x == HT - 1) begin x <= 0; y <= (y == VT - 1) ? 10'd0 : y + 10'd1; end
      else x <= x + 10'd1;
      hsync <= ~(x >= HA + HF - 1 && x < HA + HF + HS - 1);
      vsync <= ~(y >= VA + VF && y < VA + VF + VS);
    end
endmodule

module sprite #(parameter W = 16, H = 16, X0 = 100, Y0 = 60, DX = 1, DY = 1) (
  input clk, input rst, input frame, input [9:0] x, input [9:0] y, output reg on, output reg [1:0] colour);
  reg [9:0] px, py;  reg dirx, diry;
  reg [2*W-1:0] bitmap [0:H-1];  integer i;
  initial for (i = 0; i < H; i = i + 1) bitmap[i] = {W{2'b01}} << i | {W{2'b10}} >> i;
  wire [9:0] dx = x - px, dy = y - py;
  wire hit = dx < W && dy < H;
  wire [2*W-1:0] row = bitmap[dy[3:0]];
  always @(posedge clk) begin
    on <= hit && row[2*dx[3:0] +: 2] != 2'b00;
    colour <= row[2*dx[3:0] +: 2];
    if (rst) begin px <= X0; py <= Y0; dirx <= 0; diry <= 0; end
    else if (frame) begin
      if (dirx) begin if (px <= DX) dirx <= 0; px <= px - DX; end else begin if (px >= 640 - W) dirx <= 1; px <= px + DX; end
      if (diry) begin if (py <= DY) diry <= 0; py <= py - DY; end else begin if (py >= 480 - H) diry <= 1; py <= py + DY; end
    end
  end
endmodule

module text_layer (input clk, input [9:0] x, input [9:0] y, input we, input [11:0] wa, input [7:0] wd, output reg pix);
  reg [7:0] chars [0:4095];  reg [7:0] font [0:2047];  integer i;
  initial begin
    for (i = 0; i < 4096; i = i + 1) chars[i] = i ^ (i >> 5);
    for (i = 0; i < 2048; i = i + 1) font[i] = (i * 37) ^ (i >> 3);
  end
  reg [7:0] ch, bits;  reg [2:0] x1, x2;  reg [3:0] y1;
  always @(posedge clk) begin
    if (we) chars[wa] <= wd;
    ch <= chars[{y[8:4], x[9:3]}];  x1 <= x[2:0];  y1 <= y[3:0];
    bits <= font[{ch[6:0], y1}];    x2 <= x1;
    pix <= bits[~x2];
  end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire [9:0] x, y;  wire hs, vs, de, fr;  wire t, s0, s1;  wire [1:0] c0, c1;  reg [2:0] de_d;  reg [11:0] pal [0:7];  reg [11:0] rgb;
  reg [31:0] sum;  reg [11:0] wa;  reg [1:0] s0d, s1d;
  integer i;
  initial for (i = 0; i < 8; i = i + 1) pal[i] = i * 12'h249;
  // a small frame, so that every part of it comes up
  vga_timing #(.HA(160), .HF(8), .HS(16), .HB(16), .VA(60), .VF(2), .VS(2), .VB(6)) u_t (.clk(clk), .rst(rst), .ce(1'b1), .x(x), .y(y), .hsync(hs), .vsync(vs), .de(de), .frame(fr));
  text_layer u_txt (.clk(clk), .x(x), .y(y), .we(fr), .wa(wa), .wd(sum[7:0]), .pix(t));
  sprite #(.X0(20), .Y0(10), .DX(3)) u_s0 (.clk(clk), .rst(rst), .frame(fr), .x(x), .y(y), .on(s0), .colour(c0));
  sprite #(.X0(90), .Y0(30), .DX(2), .DY(2)) u_s1 (.clk(clk), .rst(rst), .frame(fr), .x(x), .y(y), .on(s1), .colour(c1));
  reg [2:0] index;
  always @(*) begin
    index = {2'b00, t};
    if (s0) index = {1'b0, c0};
    else if (s1) index = {1'b1, c1};
  end
  always @(posedge clk)
    if (rst) begin de_d <= 0; rgb <= 0; sum <= 0; wa <= 0; end
    else begin
      de_d <= {de_d[1:0], de};
      rgb <= de_d[2] ? pal[index] : 12'd0;
      sum <= {sum[30:0], sum[31]} ^ {18'd0, hs, vs, rgb};
      if (fr) wa <= wa + 12'd331;
    end
  assign q = sum;
endmodule
