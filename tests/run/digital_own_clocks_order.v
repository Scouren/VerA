//@ args: --run
// Blocks on clocks that the design makes itself, in the same time step: in which order they print is the order in which their clocks change,
// dividers as they are written, then gates as the logic settles, those with less logic first. A program does it in that order, too.
module gated(input c, input en, input [7:0] d, output reg [7:0] q);
  wire k = c & en;
  initial q = 0;
  always @(posedge k) begin q <= q + d; $display("%m %0t %0d", $time, q); end
endmodule
module deeper(input c, input r, input en, input [7:0] d, output reg [7:0] q);
  wire x = c & en; wire y = x | !en & 0; wire k = y & x;
  initial q = 0;
  always @(posedge k or negedge r) if (!r) q <= 0; else begin q <= q + d; $display("%m %0t %0d", $time, q); end
endmodule
module divided(input c, input en, input [7:0] d, output reg [7:0] q);
  reg k;
  initial begin q = 0; k = 0; end
  always @(posedge c) if (en) k <= ~k;
  always @(posedge k) begin q <= q + d; $strobe("%m %0t %0d", $time, q); end
endmodule
module chained(input c, input en, input [7:0] d, output reg [7:0] q);  // each divider behind the one before; the last stands first
  reg k1, k2, k3, k4;
  initial begin q = 0; k1 = 0; k2 = 0; k3 = 0; k4 = 0; end
  always @(posedge k4) begin q <= q + d; $display("%m %0t %0d", $time, q); end
  always @(posedge k3) k4 <= ~k4;
  always @(posedge k1) k2 <= ~k2;
  always @(posedge k2) k3 <= ~k3;
  always @(posedge c) if (en) k1 <= ~k1;
endmodule
module top;
  reg c, en, r; reg [7:0] d; integer i; wire [7:0] q0, q1, q2, q3, q4, q5, q6, q7, q8, q9;
  deeper u0(c, r, en, d, q0);
  gated u1(c, 1'b1, d + 8'd1, q1);
  divided u2(c, en, d + 8'd2, q2);
  gated u3(c, en, d + 8'd3, q3);
  divided u4(c, 1'b1, d + 8'd4, q4);
  deeper u5(c, r, 1'b1, d + 8'd5, q5);
  divided u6(c, en, d + 8'd6, q6);
  chained u7(c, en, d + 8'd7, q7);
  chained u8(c, 1'b1, d + 8'd8, q8);
  chained u9(c, en, d + 8'd9, q9);
  initial begin
    c = 0; en = 1; r = 1; d = 1;
    for (i = 0; i < 120; i = i + 1) begin #5 c = ~c; if (!c) d = d + 3; if (i == 20) en = 0; if (i == 24) en = 1; if (i == 30) r = 0; if (i == 33) r = 1; end
    $finish(0);
  end
endmodule
