//@ args: --run --std=1364-2005
// Nets with pulls and wired logic: two drivers that give 0, 1, x or z, the second also through a
// bufif1 whose enable is unknown (7.10), on every kind of net (4.6), and an I2C-like bus.
module bus(input [1:0] a, b, input en, output [7:0] y);
  wire up, down, w;
  tri1 t1; tri0 t0;
  wand an; wor o;
  wire [1:0] v;
  pullup (up); pulldown (down);
  assign (weak0, weak1) w = 1'b1;
  pullup p[1:0] (v);
  function val(input [1:0] c); val = c == 0 ? 1'b0 : c == 1 ? 1'b1 : c == 2 ? 1'bx : 1'bz; endfunction
  wire p1 = val(a), p2 = val(b);
  assign up = p1, down = p1, w = p1, t1 = p1, t0 = p1, an = p1, o = p1, v = {p2, p1};
  bufif1 (up, p2, en), (down, p2, en), (w, p2, en), (t1, p2, en), (t0, p2, en), (an, p2, en), (o, p2, en);
  assign y = {up, down, w, t1, t0, an, o, v[0]};
endmodule
module wires(inout sda, input drive);
  assign sda = drive ? 1'b0 : 1'bz;
endmodule
module tb;
  reg clk = 0, e = 1;
  reg [3:0] k = 0;
  wire [7:0] y;
  bus u(k[1:0], k[3:2], e, y);
  always #5 clk = ~clk;
  wire sda;
  reg d1 = 0, d2 = 0;
  reg [7:0] sh = 0, seen = 0, cnt = 0;
  pullup (sda);
  wires m(sda, d1), s(sda, d2);
  always @(posedge clk) begin
    cnt <= cnt + 1; d1 <= cnt[0] & cnt[2]; d2 <= cnt[1] & ~cnt[3];
    sh <= {sh[6:0], sda}; if (cnt[2:0] == 0) seen <= seen ^ sh;
  end
  integer i, j;
  initial begin
    #1;
    for (j = 0; j < 3; j = j + 1) begin
      e = j == 0 ? 1'b1 : j == 1 ? 1'b0 : 1'bx;
      for (i = 0; i < 16; i = i + 1) begin k = i; #1 $display("en %b  %0d %0d  %b", e, k[1:0], k[3:2], y); end
    end
    #3000 $display("%b %b %0d", sh, seen, cnt);
    $finish;
  end
endmodule
module through;                                // a switch passes the strength of its data on (7.10): what a pull-up gives loses to a strong 0 behind it
  wire w, q, tap;
  reg g = 1;
  pullup (w);
  bufif1 (w, 1'b1, g);
  pmos (q, w, 1'b0);
  bufif0 (q, 1'b0, g);
  assign tap = q;
  initial begin
    #3 $display("through %b %b %b", w, q, tap);
    g = 0; #1 $display("through %b %b %b", w, q, tap);
  end
endmodule
