//@ args: --run
// An `always @*` that reads what it writes (its own writes do not wake it, IEEE 1364-2005 9.7.5, 9.9.2) and runs event by event, for it calls a function
// that reads a register, under a bench of two threads that a program makes one function of: it leaves that function in the middle of the block.
module top;
  reg clk, rst, tick; reg [7:0] x, r, y; reg [31:0] n; integer i, seen;
  function [7:0] f(input [7:0] a); f = a ^ r; endfunction
  always @* begin y = f(x); y[6] = ~y[0]; end
  always @(posedge clk) if (rst) r <= 8'h15; else r <= {r[6:0], r[7] ^ r[5]};
  always @(posedge clk) if (rst) n <= 1; else n <= {n[30:0], n[31] ^ n[21] ^ n[1] ^ n[0]};
  always @(posedge tick) seen = seen + 1;
  initial begin seen = 0; tick = 0; repeat (400) begin #7 tick = 1; #3 tick = 0; end end
  initial begin
    clk = 0; rst = 1; x = 0; repeat (2) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < 300; i = i + 1) begin #5 clk = 1; #5 clk = 0; if (i % 3 == 0) x = x * 5 + 7; if (i % 50 == 1) $display("%0d %h %h %h %h", i, x, y, r, n); end
    $display("%0d", seen);
    $finish;
  end
endmodule
