//@ args: --run
// A clock that is low for no time at all: the bench wakes the blocks of the falling edge, then the logic behind `d`, then the blocks of the rising
// edge, all before it waits. Compiled loops knew only "logic first" and "logic last"; the block of the rising edge saw `w` of the old `d`,
// which the standard allows (5.4.2) and the event queue does not do.
module cell_t(input clk, input rst, input [7:0] d, output [7:0] q);
  reg [7:0] a, b, seen;
  wire [7:0] w = d ^ b;
  always @(negedge clk) if (rst) a <= 1; else a <= a + (b ^ d);
  always @(posedge clk) if (rst) begin b <= 2; seen <= 0; end else begin b <= a + w; seen <= w; end
  assign q = a ^ w;
endmodule
module top;
  reg clk, rst; reg [7:0] d; wire [7:0] q; integer i;
  cell_t u(clk, rst, d, q);
  initial begin
    clk = 0; rst = 1; d = 3;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (i = 0; i < 40; i = i + 1) begin clk = 1; #5 clk = 0; d = d * 5 + 1; end
    #1 $display("%h %h %h %h", d, q, u.seen, u.b);
    for (i = 0; i < 40; i = i + 1) begin d = d * 5 + q; clk = 1; d = d * 5 + q; #5 clk = 0; d = d + 7; end
    #1 $display("%h %h %h %h", d, q, u.seen, u.b);
  end
endmodule
