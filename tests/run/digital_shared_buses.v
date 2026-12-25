//@ args: --run
// Nets that several drivers share, in a kernel: `en ? d : 'bz`, bufif gates, ports in between, ranges, a select of all bits at an inout
// port; nobody, one, two that agree or not, and an unknown enable (7.10: 0 or nothing is x, and with a strong 0 is 0).
module drv #(parameter W = 4)(input en, input [W-1:0] d, inout [W-1:0] b);
  assign b = en ? d : {W{1'bz}};
endmodule
module low(input en, input d, output b);
  bufif0 g(b, d, en);
endmodule
module dut(input clk, input rst, input [7:0] s, input ex, output reg [31:0] q, output [7:0] now);
  reg [2:0] n; reg [3:0] a, c; reg [15:0] idle;
  wire [3:0] one, two; tri [7:0] ranged; wire g; wire [1:0] low2;
  drv u0(n[1:0] == 0, a, one[3:0]), u1(n[1:0] == 1, c, one), u2(n[1:0] == 2, a ^ c, one);
  drv v0(s[0], a, two), v1(s[1], {a[3:1], c[0]}, two[3:0]);
  assign ranged[3:0] = n[0] ? a : 4'bz;
  assign ranged[3:0] = n[0] ? 4'bz : c;
  assign ranged[7:4] = s[2] ? one : 'bz;
  bufif1 g1(g, a[0], n[2]);
  notif1 g2(g, c[1], ~n[2]);
  low w0(n[1], 1'b0, low2[0]), w1(~n[1], c[2], low2[0]), w2(ex, 1'b0, low2[1]), w3(n[0], 1'b0, low2[1]);
  always @(posedge clk) if (rst) begin n <= 0; a <= 5; c <= 9; idle <= 0; q <= 0; end
    else begin
      n <= n + 1; a <= a * 3 + s[3:0]; c <= c + a;
      if (one === 4'bz) idle <= idle + 1;
      q <= {q[30:0], q[31]} ^ {g, low2[0], ranged[3:0], one === 4'bz ? 4'd7 : one} ^ (^two === 1'bx ? 32'h100 : two === 4'bzzzz ? 32'h200 : two);
    end
  assign now = {low2, g, two ^ ranged[7:4]};
endmodule
module top;
  reg clk, rst, ex; reg [7:0] s; wire [31:0] q; wire [7:0] now; integer i;
  dut u(clk, rst, s, ex, q, now);
  initial begin
    clk = 0; rst = 1; s = 1; ex = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (i = 0; i < 200; i = i + 1) begin
      s = {s[6:0], s[7] ^ s[5] ^ s[4] ^ s[3]};
      ex = i % 50 == 20 ? 1'bx : i[3];
      #5 clk = 1; #5 clk = 0;
      if (i % 9 == 2 || i % 50 == 20) $display("%0d %h %b %b %b", i, q, now, u.ranged, u.one);
    end
    $display("%h %h", q, u.idle);
    $finish;
  end
endmodule
