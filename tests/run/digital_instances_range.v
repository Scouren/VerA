//@ args: --run
// Instances that are equal but for the declared range of a register that is written by index.
module m #(parameter L = 0, parameter I = 0)(input clk, input rst, input d, input [2:0] i, output reg [7:0] o);
  reg [L+7:L] r;
  always @(posedge clk) if (rst) begin r <= 0; o <= 0; end else begin r[i + 1] <= d; o <= r; end
endmodule
module top; reg clk, rst, d; reg [2:0] i; wire [7:0] q [0:3]; genvar g; integer n;
  generate for (g = 0; g < 4; g = g + 1) begin : u m #(g) x(clk, rst, d, i, q[g]); end endgenerate
  initial begin clk = 0; rst = 1; i = 0; d = 0; #5 clk = 1; #5 clk = 0; rst = 0;
    for (n = 0; n < 40; n = n + 1) begin i = n * 3; d = n[0] ^ n[2]; #5 clk = 1; #5 clk = 0; end
    $display("%h %h %h %h", q[0], q[1], q[2], q[3]); $finish; end
endmodule
