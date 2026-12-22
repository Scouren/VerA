//@ check: vpi
//@ run: ieee1364_callbacks.c
//@ args: --std=1364-2005
// IEEE 1364-2005 27.33: which callbacks run, when in the time step, and what they are given.
`timescale 1ns / 1ns
module top;
  reg a, b, c, d, en; reg [3:0] arr [1:0][4:6]; integer i; event ev;
  wire w; bufif1 (strong0, strong1) g1(w, a, en); wire y = a & b; wire [1:0] sum; assign sum = a + b;
  bufif0 (weak0, weak1) g2(w, a, en);
  and g3(z, a, b);
  initial begin a = 0; b = 0; en = 1; end
  // time 10: the order in the step
  initial #10 begin
    c <= 1;
    $note("active");
    #0 $note("inactive");
    $strobe("  strobe");
  end
  always @(c) if ($time > 5) $note("c, after the non-blocking update");
  // time 20 to 30: expressions, terminals, strength, an array, an event statement
  initial begin
    #20 a = 1;            // y stays 0, sum is 1, w is 1
    #1 b = 1;             // y, z, sum (2)
    #1 en = 0;            // w: strong 1 -> weak 1
    #1 arr[1][5] = 9;
    #1 -> ev;
    #1 -> ev;
  end
  // time 40: statements
  initial begin : loops
    #40 i = 0;
    while (i < 2) i = i + 1;
    repeat (2) i = i + 1;
    for (i = 0; i < 2; i = i + 1) d = i;
  end
  initial #50 $unknown_task;
  initial #60 begin force d = 1; release d; assign d = 0; deassign d; disable loops; end
  initial #70 $raise;
  initial #71 ;
  initial #72 $stop;
endmodule
