// a serial link's logic: CRC-32 over bytes, a 64-bit self-synchronising scrambler and descrambler (1 + x^39 + x^58), a byte aligner, error counters
module crc32_d8 (input clk, input rst, input clear, input en, input [7:0] d, output reg [31:0] crc);
  function [31:0] next(input [31:0] c, input [7:0] data);
    integer i;  reg [31:0] r;
    begin
      r = c ^ {24'd0, data};
      for (i = 0; i < 8; i = i + 1) r = r[0] ? (r >> 1) ^ 32'hEDB88320 : r >> 1;
      next = r;
    end
  endfunction
  always @(posedge clk) if (rst | clear) crc <= 32'hFFFFFFFF; else if (en) crc <= next(crc, d);
endmodule

module scrambler #(parameter W = 64) (input clk, input rst, input en, input [W-1:0] din, output reg [W-1:0] dout);
  reg [57:0] s, t;  reg [W-1:0] o;  integer i;
  always @(*) begin
    t = s;
    for (i = 0; i < W; i = i + 1) begin
      o[i] = din[i] ^ t[38] ^ t[57];
      t = {t[56:0], o[i]};
    end
  end
  always @(posedge clk) if (rst) begin s <= 58'h2AAAAAAAAAAAAAA; dout <= 0; end else if (en) begin s <= t; dout <= o; end
endmodule

module descrambler #(parameter W = 64) (input clk, input rst, input en, input [W-1:0] din, output reg [W-1:0] dout);
  reg [57:0] s, t;  reg [W-1:0] o;  integer i;
  always @(*) begin
    t = s;
    for (i = 0; i < W; i = i + 1) begin
      o[i] = din[i] ^ t[38] ^ t[57];
      t = {t[56:0], din[i]};
    end
  end
  always @(posedge clk) if (rst) begin s <= 58'h0; dout <= 0; end else if (en) begin s <= t; dout <= o; end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [63:0] frame, prev;  reg [63:0] d1, d2;  reg [2:0] byte_cnt;  reg [9:0] frames;  reg [15:0] errors;  reg [5:0] slip;
  wire [31:0] crc_tx, crc_rx;  wire [63:0] line, back;  reg [63:0] line_d;
  wire word = byte_cnt == 3'd7;
  crc32_d8 u_tx (.clk(clk), .rst(rst), .clear(1'b0), .en(1'b1), .d(frame[8*byte_cnt +: 8]), .crc(crc_tx));
  crc32_d8 u_rx (.clk(clk), .rst(rst), .clear(1'b0), .en(frames > 4), .d(back[8*byte_cnt +: 8]), .crc(crc_rx));
  scrambler #(64) u_s (.clk(clk), .rst(rst), .en(word), .din(frame), .dout(line));
  descrambler #(64) u_d (.clk(clk), .rst(rst), .en(word), .din(line_d), .dout(back));
  // a flipped bit now and then on the line
  always @(posedge clk)
    if (rst) begin
      frame <= 64'h0123456789ABCDEF; prev <= 0; byte_cnt <= 0; frames <= 0; errors <= 0; line_d <= 0; d1 <= 0; d2 <= 0; slip <= 0;
    end else begin
      byte_cnt <= byte_cnt + 1;
      if (word) begin
        frame <= {frame[62:0], frame[63] ^ frame[62] ^ frame[60] ^ frame[59]} + 64'h9E3779B97F4A7C15;
        frames <= frames + 1; slip <= slip + 7;
        line_d <= line ^ (frames[5:0] == 6'd17 ? 64'd1 << slip : 64'd0);
        d1 <= frame; d2 <= d1; prev <= d2;
        if (frames > 4 && back != prev) errors <= errors + 1;
      end
    end
  assign q = crc_tx ^ crc_rx ^ {errors, 6'd0, frames};
endmodule
