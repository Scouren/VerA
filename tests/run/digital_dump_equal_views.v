//@ args: --run
// A dump of many equal instances in one component, whose nets one function computes for all of them, and a net that is
// one of theirs, chosen at run time: constants that differ, x in the registers of one and in the choice, an instance
// that rests, a memory, an input that only the nets read. (unittests/test_views.cpp counts its code.)
module cell_t #(parameter ME = 0) (input clk, input rst, input en, input [7:0] d, input [7:0] look, output [31:0] q);
  integer i;
  reg [15:0] a, b;
  reg [7:0] m [0:15];
  wire [15:0] s = a % (b | 1);
  wire [15:0] p = (s * b) ^ (m[a[3:0]] << s[2:0]);
  wire [7:0] r = m[p[3:0]] + m[s[3:0]] + ME;
  wire [7:0] seen = look ^ p[7:0];
  assign q = {p, r, s[7:0]} ^ (a / (r | 1));
  always @(posedge clk)
    if (rst) begin
      a <= 16'h1357 + ME * 291;
      b <= ME == 2 ? 16'hx1 : ~ME;
      for (i = 0; i < 16; i = i + 1) m[i] <= ME + i;
    end else if (en) begin
      a <= b + d;
      b <= p ^ q[31:16];
      m[a[3:0]] <= r;
    end
endmodule
module top;
  parameter N = 12;
  reg clk = 0, rst = 1;
  reg [7:0] d = 1, look = 0;
  wire [31:0] q [0:N-1];
  genvar g;
  generate for (g = 0; g < N; g = g + 1) begin : u
    cell_t #(g) c(clk, rst, g != 3, d, look, q[g]);
  end endgenerate
  integer sel = 0, edges = 0, fd, k, sum;
  wire [31:0] qs = q[sel];
  wire [15:0] half = qs[31:16] + q[1][15:0];
  reg [8*100:1] text;
  always @(posedge q[0][0]) edges = edges + 1;
  initial begin
    $dumpfile("digital_dump_equal_views.vcd"); $dumpvars;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (k = 0; k < 60; k = k + 1) begin
      sel = k % 11 == 7 ? 32'bx : (sel === 32'bx) ? k % N : (sel + 5) % N;
      if (k % 3 == 0) look = look + 17;
      d = d * 5 + 1;
      #5 clk = 1; #5 clk = 0;
      if (k % 10 == 0) $display("%0t %h %h %0d", $time, qs, half, edges);
      if (k == 30) force u[4].c.a = 16'h5a5a;
      if (k == 33) release u[4].c.a;
    end
    #1 $dumpoff; $dumpflush;
    rst = 1; sel = 0; sum = 0;  // nobody but this loop looks from here on
    for (k = 0; k < 40; k = k + 1) begin
      #5 clk = 1; #5 clk = 0; rst = 0;
      sel = (sel + 7) % N; if (sel == 2) sel = 3;
      #1 sum = {sum[30:0], sum[31]} ^ qs ^ half;
    end
    $display("%h", sum);
    fd = $fopen("digital_dump_equal_views.vcd", "r"); k = 0; sum = 0;
    while ($fgets(text, fd)) begin
      k = k + 1;
      if (k > 3) for (sum = sum; text != 0; text = text >> 8) sum = sum * 31 + text[8:1];
    end
    $display("%0d lines, %h", k, sum);
  end
endmodule
