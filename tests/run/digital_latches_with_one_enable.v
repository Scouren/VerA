//@ args: --run --std=1364-2005
// Latches that open together are evaluated together, and not at all while they are closed: both phases of a clock, an
// enable that is an input, one that is a register, one that is x or z now and then, data that comes through open ones,
// a latch that also keeps its value while it is open, one that is cleared while it is closed.
module stage #(parameter ME = 0) (input clk, input en, input rst, input [15:0] d, output [15:0] o, output [15:0] seen);
  reg [15:0] m, s, through, some, cleared; reg slow;
  always @* if (!clk) m = d + ME;
  always @* if (clk) s = rst ? 0 : m ^ {m[7:0], m[15:8]};
  always @* if (en) through = s + d;
  always @* if (slow) some = rst ? 0 : through ^ m;
  always @* if (!en) begin if (d[ME % 16] | rst) cleared = d; end
  always @(posedge clk) slow <= m[0] ^ rst;  // (not d: it changes with clk)
  reg [15:0] zero; always @* if (rst) zero = 0; else if (clk) zero = through;
  assign o = s, seen = through ^ some ^ cleared ^ zero;
endmodule

module top;
  reg clk, en, rst; reg [31:0] r; wire [15:0] w [0:24], seen [0:23]; reg [31:0] a, b; integer k, i;
  assign w[0] = r[15:0];
  genvar g;
  generate for (g = 0; g < 24; g = g + 1) begin : c
    stage #(g * 5 + 1) u(clk, en, rst, w[g], w[g + 1], seen[g]);
  end endgenerate
  initial begin
    clk = 0; en = 1; rst = 1; r = 32'h1234567;
    repeat (8) #2 clk = ~clk;
    en = 0; #1 en = 1; #1 rst = 0;
    for (k = 0; k < 400; k = k + 1) begin
      r = {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]};
      #2 clk = 1; #1 if (r[3]) en = ~en;
      #1 r = {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]}; #1 clk = 0; #1;
      if (k == 150) en = 1'bx;
      if (k == 210) clk = 1'bz;
      if (k == 260) begin en = 1; #1 rst = 1; #1 rst = 0; end
      if (k % 40 == 39 || k == 151 || k == 211) begin
        a = 0; b = 0;
        for (i = 0; i < 24; i = i + 1) begin a = a * 31 + w[i + 1]; b = b * 31 + seen[i]; end
        $display("%0d %h %h %h %h", k, a, b, w[24], seen[3]);
      end
    end
  end
endmodule
