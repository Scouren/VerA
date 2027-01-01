//@ args: --run
// `disable` of a block that the statement stands in (IEEE 1364-2005 10.3): out of a loop, on to its next turn, out of two loops, in
// clocked blocks, logic, a function and a loop whose length the text does not give. What was assigned with `<=` before stays.
module top;
  reg clk, rst; reg [15:0] l; reg [3:0] first, last, pair; reg [7:0] odd, seen; reg [4:0] len; integer i, j, k, m, n, t;
  function [3:0] top_bit(input [15:0] v); integer b; begin : look top_bit = 0; for (b = 15; b >= 0; b = b - 1) if (v[b]) begin top_bit = b; disable look; end end endfunction
  always @* begin : find first = 15; for (i = 0; i < 16; i = i + 1) if (l[i]) begin first = i; disable find; end end
  always @(posedge clk) last <= rst ? 0 : top_bit(l);
  always @(posedge clk) begin odd <= 0; for (j = 0; j < 8; j = j + 1) begin : turn if (!l[j]) disable turn; odd[j] <= l[j + 8]; end end
  always @(posedge clk) begin : both
    pair <= 0;
    for (k = 0; k < 4; k = k + 1) begin : outer
      for (m = 0; m < 4; m = m + 1) begin
        if (l[k * 4 + m] && m == 2) disable outer;
        if (l[k * 4 + m] && l[15 - k]) begin pair <= {k[1:0], m[1:0]}; disable both; end
      end
    end
  end
  always @(posedge clk) begin : count n = 0; len <= 31; while (n < 20) begin n = n + 1; if (l >> n == 1) disable count; len <= n; end end
  always @(posedge clk) begin : again seen <= seen << 1; repeat (3) begin if (l[0]) disable again; seen[0] <= l[1]; end if (rst) seen <= 0; end
  initial begin
    clk = 0; rst = 1; l = 16'h1000; repeat (2) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (t = 0; t < 200; t = t + 1) begin
      #5 clk = 1; #5 clk = 0;
      if (t % 20 < 4) $display("%h: %d %d %b %h %d %b", l, first, last, odd, pair, len, seen);
      l = {l[14:0], l[15] ^ l[13] ^ l[12] ^ l[10]};
    end
    $finish;
  end
endmodule
