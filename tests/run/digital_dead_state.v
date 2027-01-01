//@ args: --run --std=1364-2005
// State that nobody can see, with x in it: registers without a reader, the upper halves of a
// memory, and x that does reach an output (it has to stay).
module dut(input clk, rst, input [15:0] s, output reg [15:0] acc, output [7:0] low, output reg bad);
  reg [31:0] u, v, m[0:15];
  reg [15:0] k;
  reg [3:0] p;
  reg [7:0] never, half;
  wire [31:0] t = u + v;                   // of x: nobody ever gives u and v a value
  wire [31:0] y = m[s[3:0]];
  always @(posedge clk)
    if (rst) begin acc <= 1; k <= 7; p <= 0; bad <= 0; end
    else begin
      p <= p + 1;
      k <= {k[14:0], k[15] ^ k[3]} + s;
      m[p] <= {t[31:16], k};
      u <= {u[30:0], v[3]} ^ t; v <= t ^ {k, k};
      never <= never + 1;
      half <= {never[3:0], k[3:0]};
      acc <= {acc[14:0], acc[15]} ^ k ^ ((^y[15:0]) === 1'bx ? 16'd0 : y[15:0]);
      bad <= &{1'b0, half[7:4]} | (^t === 1'bx) & s[0];   // here an x of t is seen
    end
  assign low = half & 8'h0f;               // `and` with 0 hides it, bit by bit
endmodule
module top;
  reg clk = 0, rst = 1;
  reg [15:0] s = 1;
  wire [15:0] acc;
  wire [7:0] low;
  wire bad;
  reg [15:0] sum = 0;
  dut u(clk, rst, s, acc, low, bad);
  always #5 clk = ~clk;
  always @(negedge clk) begin s <= {s[14:0], s[15] ^ s[13] ^ s[12] ^ s[10]}; if (!rst) sum <= {sum[14:0], sum[15]} ^ acc ^ bad; end
  initial begin
    #22 rst = 0;
    repeat (6) @(negedge clk) $display("%h %h %b %h", acc, low, bad, sum);
    #5000 $display("%h %h %b %h", acc, low, bad, sum);
    $finish;
  end
endmodule
