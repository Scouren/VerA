//@ args: --run --std=1364-2005
// A variable that one clocked process writes with `=` and others of the same clock read: those
// later in the text see the new value (11.4.2 leaves the order open; it is the order of the text).
// (The bench does not look at `n` and `twice`: they would be seen in the middle of a time step.)
module tb;
  reg clk = 0, rst = 1;
  reg [7:0] n, before, after, twice, other;
  reg [15:0] acc;
  wire [7:0] seen = n ^ 8'h0f;
  reg [7:0] mem[0:3];
  integer i;
  always #5 clk = ~clk;
  always @(posedge clk) before <= n;
  always @(posedge clk) if (rst) n = 0; else n = n + 3;
  always @(posedge clk) begin
    after <= n;
    twice = n + n;
    mem[n[1:0]] <= twice;
  end
  always @(posedge clk) if (rst) acc <= 0; else acc <= acc + twice + mem[2'd3 & twice[2:1]];
  always @(posedge clk) other <= seen;
  initial begin
    for (i = 0; i < 4; i = i + 1) mem[i] = 0;
    #12 rst = 0;
    for (i = 0; i < 6; i = i + 1) @(negedge clk) $display("%0d %0d %0d %h", before, after, acc, other);
    #20000 $display("%0d %0d %0d %h %h", before, after, acc, other, mem[1]);
    $finish;
  end
endmodule
