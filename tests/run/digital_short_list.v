//@ args: --run --std=1364-2005
// An event list that does not name everything its process reads: the process runs when a listed
// name changes and keeps what it has when another does (9.7.4), as a latch does.
module tb;
  reg clk = 0;
  reg [7:0] a = 0, b = 0, c = 0;
  reg [7:0] y, w, v;
  always @(a) y = a + b;               // b is not listed
  always @(a or c) begin w = c; if (a[0]) w = w ^ b; end
  always @(y) v = y - a;               // hangs on one that is short itself
  // The same between registers of one clock.
  reg [7:0] ra = 1, rb = 1, sum = 0;
  reg [7:0] ry = 7;
  always #5 clk = ~clk;
  always @(posedge clk) begin if (rb[1]) ra <= ra + rb; rb <= rb + 3; sum <= sum + ry; end
  always @(ra) ry = ra ^ rb;
  // ... and an update that is on its way: a new value of the name comes before it.
  reg [7:0] rd = 0, n = 0, ld;
  always @(posedge clk) rd <= #7 rd + 1;
  always @(n) ld = n + rd;
  initial #20 forever #20 n = n + 16;
  always @(posedge clk) if ($time > 100 && $time < 200) $display("late        %0d %0d %0d", n, rd, ld);
  initial begin
    #1 b = 5;                      #1 $display("b alone     %0d %0d", y, w);
    a = 1;                         #1 $display("a           %0d %0d %0d", y, w, v);
    b = 9;                         #1 $display("b alone     %0d %0d %0d", y, w, v);
    a = 2; b = 7;                  #1 $display("a, b        %0d %0d %0d", y, w, v);
    b = 3; a = 3;                  #1 $display("b, a        %0d %0d %0d", y, w, v);
    c = 4;                         #1 $display("c           %0d %0d %0d", y, w, v);
    a = 3;                         #1 $display("a, no change %0d %0d %0d", y, w, v);
    repeat (5) @(negedge clk) $display("%0d %0d %0d %0d", ra, rb, ry, sum);
    #5000 $display("%0d %0d %0d %0d", ra, rb, ry, sum);
    $finish;
  end
endmodule
