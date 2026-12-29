//@ args: --run
// Logic that calls a function which reads a register of the module is not evaluated when that register changes (IEEE 1364-2005 6.1, 9.7.5: the
// function's own reads are in no list). In the kernels: a block that reads what it writes, one that waits for a net of the same kind, and
// one that waits for a register which changes and changes back within a time step.
module dut(input clk, input rst, input [7:0] y, input e, output n3, output reg [15:0] c1, output reg [15:0] c2, output [15:0] c3);
  reg [39:0] r0; reg [3:0] t; integer k;
  function [31:0] f0(input [7:0] a0); f0 = r0 ^ a0; endfunction
  assign n3 = f0(e) >= 5;
  always @* c1 = f0(y | n3);
  always @* begin c2 = y; for (k = 0; k < 3; k = k + 1) begin c2 = {c2, c2} >> 1; c2 = f0(y | e) + c2; end end
  assign c3 = t[3] ^ f0(0);
  always @(posedge clk) if (rst) r0 <= 40'hebd0c79bbe; else if (e) r0 <= r0 * 5 + y;
  always @(posedge clk) if (rst) t <= 0; else begin t <= y[3:0]; if (!y[4]) t <= 0; end
endmodule
module top;
  reg clk, rst, e; reg [7:0] y; wire [15:0] c1, c2, c3; wire n3; integer i;
  dut u(clk, rst, y, e, n3, c1, c2, c3);
  initial begin
    clk = 0; rst = 1; y = 0; e = 0;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (i = 0; i < 24; i = i + 1) begin y = i * 37; e = i[0]; #5 clk = 1; #5 clk = 0; $display("%0d %b %h %h %h", i, n3, c1, c2, c3); end
    $finish;
  end
endmodule
