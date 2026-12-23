//@ args: --emit=rtlil
//@ exit: 1
// Each process and item is judged by itself; nothing is written.
module refuse_statements(input clk, clk2, rst, d, input [3:0] n, output reg [15:0] q, inout io);
  integer i;
  real x;
  event e;
  reg f1, f2;
  always @(posedge clk) begin q[0] <= d; #5 q[0] <= 0; end
  always @(posedge clk) begin q[1] <= d; @(posedge clk2) q[1] <= 0; end
  always @(posedge clk) begin wait (d); q[2] <= d; end
  always @(posedge clk) fork q[3] <= d; join
  always @(posedge clk) force f1 = d;
  always @(posedge clk) assign f2 = d;
  always @(posedge clk) x = d;
  always @(posedge clk) q[6] <= $random;
  always @(posedge clk) -> e;
  always @(posedge clk) begin i = 0; while (d) i = i + 1; end
  always #5 q[7] = ~q[7];
  always @(posedge clk or rst) q[8] <= d;
  always @(posedge clk or posedge clk2) q[9] <= d;
  always @(posedge clk or negedge clk) q[10] <= d;
  always @(posedge clk) q[11] <= 1'bz;
  always @(posedge clk) q[12] <= d;
  always @(posedge clk2) q[12] <= d;
  always @(posedge clk) begin : named q[13] <= other.hidden; end
  always @(posedge clk or posedge rst) if (rst) begin if (d) q[14] <= 1; end else q[14] <= d;
  initial q[15] = d;
  tran (io, w);
  refuse_other other(d);
endmodule
module refuse_other(input d);
  wire hidden = d, d2;
  assign d2 = d, d2 = ~d;
  assign d = 1'b0;
  trireg t;
  assign t = d ? 1'b1 : 1'bz;
endmodule
