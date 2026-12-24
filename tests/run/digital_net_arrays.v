//@ args: --run
// Net arrays of which some elements are constants, some go through a function that others write or that reads nothing, and
// some are never driven: read in a kernel, by $display between edges, and by an index (found by the fuzzer, functions 3112, 4022, 4037).
module cells(input clk, input rst, input [31:0] x, input [1:0] i, input e, output [31:0] q, output [7:0] now);
  reg [31:0] r, t;
  reg [39:0] keep;
  function [7:0] two; input a; two = 2; endfunction
  function [15:0] bit21; input [39:0] a; bit21 = a[21] + 1; endfunction
  wire [7:0] a [0:1], b [0:3];
  assign a[0] = 5;
  assign a[1] = two(1'b1);
  assign b[0] = 1;
  assign b[1] = b[0] + (x ^ bit21(e));
  assign b[2] = b[1] + bit21(x + b[0]);
  wire [7:0] pick = b[i];
  integer k;
  always @(posedge clk) if (rst) r <= 7; else r <= (keep[6] & 1'b0) ^ {r[23:0], a[1]} ^ a[0];
  always @(posedge clk) if (rst) t <= 0; else t <= {t[27:0], t[31:28]} ^ pick;
  always @(posedge clk)
    if (rst) keep <= 40'hdd057aca6b;
    else if (x[7:0] == 9) for (k = 0; k < 40; k = k + 1 + (i == 0)) keep[k] <= ~keep[k];
    else keep <= {keep[38:0], keep[39]};
  assign q = r ^ t ^ keep;
  assign now = b[1] ^ b[2];
endmodule
module top;
  reg clk, rst, e; reg [31:0] x; reg [1:0] i; wire [31:0] q; wire [7:0] now;
  integer n, seed;
  cells c(.clk(clk), .rst(rst), .x(x), .i(i), .e(e), .q(q), .now(now));
  initial begin
    clk = 0; rst = 1; x = 0; i = 0; e = 0; seed = 5;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (n = 0; n < 200; n = n + 1) begin
      x = $random(seed); i = n % 3; e = n >> 4;
      if (n % 8 == 1) begin #1 $display("%0d %h %h", n, now, c.b[1]); x = x + 1; #1 $display("%0d %h %h", n, now, c.pick); end
      #5 clk = 1; #5 clk = 0;
      if (n % 25 == 3) $display("%0d %h", n, q);
    end
    i = 3;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%h", q);
    $finish;
  end
endmodule
