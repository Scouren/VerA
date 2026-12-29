//@ args: --run
// Benches with `fork`, named events and disabled blocks beside a design in its kernels (src/backend/digital_fuse.h): branches that end in either
// order, a fork in a branch, a time-out that ends the other branch, a block that another thread ends while its branches wait, a task with a
// fork in it from two places, two threads in one task's block when a third disables it, a loop left by `disable` (IEEE 1364-2005 9.7.3, 9.8.2, 10.3).
`timescale 1ns/1ns
module dut(input clk, input rst, input start, output reg busy, output reg done, output reg [15:0] n);
  reg [3:0] c;
  always @(posedge clk)
    if (rst) begin busy <= 0; done <= 0; n <= 0; c <= 0; end
    else begin
      done <= 0; n <= {n[14:0], n[15] ^ n[2]} + {12'd0, c};
      if (start && !busy) begin busy <= 1; c <= n[3:0]; end
      else if (busy) begin c <= c - 1; if (c == 0) begin busy <= 0; done <= 1; end end
    end
endmodule
module top;
  reg clk, rst, start; wire busy, done; wire [15:0] n; event go, seen; integer i, late, ends, both; reg [31:0] sum; reg hold;
  dut u(clk, rst, start, busy, done, n);
  initial clk = 0;
  always #5 clk = ~clk;
  task run(input integer limit);
    begin
      @(negedge clk) start = 1; @(negedge clk) start = 0;
      fork : race
        begin @(posedge done); ends = ends + 1; disable race; end
        begin repeat (limit) @(posedge clk); late = late + 1; disable race; end
      join
      sum = {sum[30:0], sum[31]} ^ {n, 15'd0, done};
    end
  endtask
  task pause(input integer k); begin : body repeat (20) begin @(posedge clk); if (hold) both = both + k; end end endtask
  always @(seen) sum = sum + 3;
  always @(go or seen) both = both + 1;
  initial begin
    rst = 1; start = 0; late = 0; ends = 0; both = 0; sum = 1; hold = 0;
    #22 rst = 0;
    for (i = 0; i < 40; i = i + 1) begin
      run(i[2:0] + 3);
      if (i % 4 == 1) -> go;
      fork
        begin #3 sum = sum ^ 32'h10; fork #4 sum = sum + 1; begin #2 -> seen; end join sum = sum << 1 | sum[31]; end
        #(6) sum = sum + 5;
        if (i[0]) @(posedge clk) sum = ~sum; else #1;
      join
      if (i % 10 == 9) $display("%0t %h late %0d ends %0d both %0d", $time, sum, late, ends, both);
    end
    hold = 1;
    fork
      pause(1);
      begin #7 pause(100); both = both + 1000; end
      begin #63 disable pause.body; both = both + 10000; end
    join
    $display("%0t %h both %0d", $time, sum, both);
    begin : outer
      for (i = 0; i < 100; i = i + 1) begin : turn
        @(posedge clk);
        if (n[0]) disable turn;
        both = both + 1;
        if (both[4:0] == 0) disable outer;
      end
    end
    $display("%0t i %0d both %0d", $time, i, both);
    fork : last
      begin : slow #500 $display("never"); end
      begin #40 disable slow; #5 -> go; end
      begin @(go) disable last; end
    join
    $display("%0t %h %0d", $time, sum, both);
    $finish;
  end
  always @(posedge clk) if (!rst) begin : quiet sum = sum ^ {31'd0, busy}; if (sum[0]) disable quiet; sum = {sum[0], sum[31:1]}; end
endmodule
