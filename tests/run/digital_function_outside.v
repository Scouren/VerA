//@ args: --run --std=1364-2005
// A function that reads variables of its module: `assign y = f(a)` waits for its operand `a`
// alone (6.1.2), and @* does not list what the function reads by itself (9.7.5).
module tb;
  reg clk = 0;
  reg [7:0] a = 0, k = 1;
  wire [7:0] y = f(a);
  reg [7:0] z;
  always @* z = f(a) ^ 8'h80;
  function [7:0] f(input [7:0] x); f = x * k; endfunction
  reg [7:0] n = 0, key = 3, sum = 0;
  wire [7:0] m = g(n);
  function [7:0] g(input [7:0] x); begin g = x ^ key; if (key[2]) g = g + 1; end endfunction
  always #5 clk = ~clk;
  always @(posedge clk) begin n <= n + 1; if (n[1:0] == 3) key <= key + n; sum <= {sum[6:0], sum[7]} ^ m; end
  initial begin
    #1 a = 3;        #1 $display("a       %0d %h", y, z);
    k = 5;           #1 $display("k alone %0d %h", y, z);
    a = 4;           #1 $display("a       %0d %h", y, z);
    repeat (6) @(negedge clk) $display("%0d %0d %0d %h", n, key, m, sum);
    #5000 $display("%0d %0d %0d %h", n, key, m, sum);
    $finish;
  end
endmodule
