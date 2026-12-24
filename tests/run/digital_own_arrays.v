//@ args: --run
// `=` to elements of arrays in clocked blocks and in logic: constant indices, loop variables, variables, and an index that is out of
// range or unknown (no write, 5.2.2); a memory that one block writes and reads back in the same cycle; part selects by a loop
// variable of a vector of 80 bits; `while` loops, one with an unknown condition; loop variables that several blocks share.
module sorter(input clk, input rst, input [79:0] s, output reg [31:0] sum, output [7:0] top3);
  integer i, j;
  reg [7:0] v [0:7]; reg [7:0] t; reg [2:0] at; reg [79:0] p, r;
  reg pick [1:3]; reg [1:0] which;
  always @* begin   // which of three asks: the last one
    for (i = 1; i <= 3; i = i + 1) pick[i] = 0;
    which = s[1:0];
    pick[which] = s[5];                       // which == 0: no element
  end
  assign top3 = {5'd0, pick[1], pick[2], pick[3]};
  always @(posedge clk) begin
    for (i = 0; i < 8; i = i + 1) v[i] = s[i * 10 +: 8];
    for (i = 0; i < 7; i = i + 1)
      for (j = 0; j < 7 - i; j = j + 1)
        if (v[j] > v[j + 1]) begin t = v[j]; v[j] = v[j + 1]; v[j + 1] = t; end
    at = s[12:10];
    v[at] = v[at] ^ 8'h55;
    v[{1'b1, at}] = 0;                        // out of range
    for (i = 0; i < 20; i = i + 1) p[i * 4 +: 4] = v[i % 8][3:0] + i;
    r = p ^ (p >> 7);
    if (rst) sum <= 0; else sum <= {sum[30:0], sum[31]} ^ r[79:48] ^ r[31:0] ^ {v[0], v[3], v[5], v[7]};
  end
endmodule
module stack(input clk, input rst, input [15:0] d, input push, output reg [15:0] q, output reg [6:0] n);
  reg [15:0] m [0:99];
  always @(posedge clk) if (rst) begin n = 0; q <= 0; end else begin
    if (push && n < 100) begin m[n] = d; n = n + 1; end
    m[n - 1] = m[n - 1] + 1;                  // what was just written
    if (!push && n > 1) n = n - 1;
    q <= m[n - 1];
  end
endmodule
module gcd(input clk, input [15:0] a, b, input c, output reg [15:0] g, output reg [4:0] turns);
  reg [15:0] x, y, t; reg [4:0] n;
  always @(posedge clk) begin
    x = a; y = b; n = 0;
    while (y != 0) begin t = x % y; x = y; y = t; n = n + 1; end
    g <= x; turns <= n;
    while (c) begin turns <= 5'h1f; n = n + 1; end
  end
endmodule
module top;
  reg clk, rst, c; reg [79:0] s; wire [31:0] sum; wire [7:0] top3; wire [15:0] q, g; wire [6:0] n; wire [4:0] turns; reg [31:0] all; integer k;
  sorter u1(clk, rst, s, sum, top3);
  stack u2(clk, rst, s[15:0], s[17] | s[20], q, n);
  gcd u3(clk, {s[14:0], 1'b1}, s[45:30], c, g, turns);
  always @(posedge clk) if (rst) s <= 80'h1234_5678_9abc_def0_1357; else s <= {s[78:0], s[79] ^ s[42] ^ s[41] ^ s[0]};
  initial begin
    clk = 0; rst = 1; all = 0;                // c is unknown: the second loop has no turn
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0;
    for (k = 0; k < 400; k = k + 1) begin
      #5 clk = 1; #5 clk = 0; #1 all = {all[30:0], all[31]} ^ sum ^ {q, g} ^ {n, turns, top3};
      if (k % 50 == 49) $display("%0t %h %h %h %h %0d %0d %b", $time, all, sum, q, g, n, turns, top3);
    end
    #1 c = 0; #5 clk = 1; #1 $display("%h %0d", g, turns);
    $finish;
  end
endmodule
