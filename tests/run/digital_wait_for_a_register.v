//@ args: --run
// Benches that `wait` for registers of the design by their names, and read others behind it. In a compiled program such a bench is one function with the
// design's kernels in it, and the condition goes by the registers as that function has them.
`timescale 1ns/1ns
module counter(input clk, input start, input [7:0] d);
  reg [3:0] n = 0; reg [7:0] sum = 0, last = 0; reg done = 0, odd = 0; reg [1:0] phase = 0;
  always @(posedge clk) n <= start ? 0 : n + (n != 15);
  always @(posedge clk) sum <= start ? 0 : sum + d;
  always @(posedge clk) done <= n == 9;
  always @(posedge clk) begin last <= d; odd <= ~odd; end
  always @(posedge clk) phase <= phase + 1;
endmodule
module digital_wait_for_a_register;
  reg clk = 0, start = 0; reg [7:0] d = 1, got; integer k, seen = 0;
  counter u(clk, start, d);
  always #5 clk = ~clk;
  always @(negedge clk) d <= d * 3 + 1;
  initial begin
    for (k = 0; k < 4; k = k + 1) begin
      @(negedge clk) start = 1; @(negedge clk) start = 0;
      wait (u.done);
      got = u.sum;
      $display("%0t run %0d: %0d, last %0d", $time, k, got, u.last);
      wait (!u.done);
    end
    wait (u.phase == 3 && u.odd) $display("%0t phase %0d sum %0d", $time, u.phase, u.sum);
    wait (u.n > 12 | u.sum[7]) got = u.last;
    $display("%0t n %0d %0d, seen %0d", $time, u.n, got, seen);
    $finish;
  end
  initial forever begin wait (u.phase[1]); seen = seen + u.odd; wait (!u.phase[1]); end
  initial begin wait (u.n == 7); got = u.sum; $display("%0t first 7: %0d", $time, got); end
  initial #5000 begin $display("%0t: somebody still waits", $time); $finish; end
endmodule
