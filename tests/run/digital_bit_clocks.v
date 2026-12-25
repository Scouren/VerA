//@ args: --run --std=1364-2005
// Events on bits and on expressions (9.7.2: an edge looks at the least significant bit).
module tff(input c, r, output reg q);
  always @(posedge c or posedge r) if (r) q <= 0; else q <= ~q;
endmodule
module tb;
  reg clk = 0, rst = 1, en = 0;
  always #5 clk = ~clk;
  genvar i;
  // A ripple counter in one vector, and the same from instances.
  reg [7:0] c;
  wire [7:0] d;
  generate
    for (i = 0; i < 8; i = i + 1) begin : r
      if (i == 0) begin
        always @(posedge clk or posedge rst) if (rst) c[0] <= 0; else c[0] <= ~c[0];
        tff t(clk, rst, d[0]);
      end else begin
        always @(negedge c[i-1] or posedge rst) if (rst) c[i] <= 0; else c[i] <= ~c[i];
        tff t(~d[i-1], rst, d[i]);
      end
    end
  endgenerate
  // A tap of a counter, a gated clock, an inverted one, a whole vector as a clock, a chosen bit.
  reg [3:0] n = 0;
  reg [7:0] tap = 0, gated = 0, inv = 0, bus = 0, chosen = 0;
  reg [1:0] sel = 1;
  always @(posedge clk) n <= n + 1;
  always @(posedge n[2]) tap <= tap + 1;
  always @(posedge (clk & en)) gated <= gated + 1;
  always @(posedge ~clk) inv <= inv + 1;
  always @(posedge n) bus <= bus + 1;
  always @(posedge n[sel]) chosen <= chosen + 1;
  always @(negedge clk) en <= ^n;
  initial begin
    #12 rst = 0;
    repeat (4) begin #95 $display("%0d %0d  %0d %0d %0d %0d %0d", c, d, tap, gated, inv, bus, chosen); end
    #3 sel = 2;
    #4002 $display("%0d %0d  %0d %0d %0d %0d %0d", c, d, tap, gated, inv, bus, chosen);
    #10 rst = 1; #10 $display("%0d %0d", c, d);
    $finish;
  end
endmodule
module pulse;                                  // a bit that comes and goes within a time step has had both edges (9.7.2, 11.2)
  reg a = 0, b = 0;
  reg [2:0] c = 0;
  integer i, up = 0, both = 0, seen = 0;
  always @(posedge c[1]) up = up + 1;
  always @(posedge (a ^ b)) both = both + 1;
  always @(posedge (a & c[2])) seen = seen + 1;
  initial begin
    #1 c[1] = 1; c[1] = 0;
    #1 c = 4; #1 a = 1; #1 a = 0;              // seen once, both once
    #1 a <= 1; b <= 1;                         // both: one of the two is first
    #1 $display("pulse %0d %0d %0d", up, both, seen);
  end
endmodule
