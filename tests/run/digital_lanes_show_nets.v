//@ args: --run
// The cells are two kinds of two lanes each, and both lanes of a kind give their `q` outside. Whether they can show it in one way is tried
// first; where they cannot (one of them reads what the other does not), they stay as they were. The check of the components (an internal
// error, --verify-each) took what was left of the attempt for two kinds.
module cell1 #(parameter X = 0, Y = 0) (input clk, rst, input [3:0] s, w, output reg [3:0] a, output [3:0] q);
  reg [3:0] b, c, turned;
  integer k;
  always @* begin
    turned = c[1] ? X ^ Y : X;
    for (k = 0; k < 3; k = k + 1) if (a[k]) turned = {turned[2:0], turned[3]} ^ X;
  end
  assign q = w > X ? {2{s[2]}} : b;
  always @(posedge clk) if (rst) a <= X; else a <= a + 3;
  always @(posedge clk) if (rst) c <= 3; else c <= {3{w[0]}};
endmodule
module digital_lanes_show_nets;
  reg clk = 0, rst = 1;
  integer t;
  wire [3:0] a[0:3], q[0:3];
  cell1 #(0, 0) u0(clk, rst, a[2], a[1], a[0], q[0]);
  cell1 #(1, 0) u1(clk, rst, a[3], a[0], a[1], q[1]);
  cell1 #(0, 1) u2(clk, rst, a[0], a[3], a[2], q[2]);
  cell1 #(1, 1) u3(clk, rst, a[1], a[2], a[3], q[3]);
  always #5 clk = ~clk;
  initial begin
    #12 rst = 0;
    for (t = 0; t < 12; t = t + 1) #10 $display("%0d %h %h", t, a[t % 4], q[(t * 7) % 4]);
    $finish(0);
  end
endmodule
