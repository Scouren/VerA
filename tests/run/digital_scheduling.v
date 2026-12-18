//@ args: --run
// The stratified event queue of IEEE 1364-2005 clause 11: blocking and non-blocking
// assignments, #0, intra-assignment delays, $strobe and $monitor in the postponed
// region, event controls, named events, wait, fork-join and disable.
`timescale 1ns/1ns
module top;
  reg a, b, clk;
  reg [3:0] q, d;
  event go;
  integer n;
  initial begin
    $monitor("monitor t=%0t q=%0d", $time, q);
    a = 0; b = 1;
    // 9.2.2: both right-hand sides are read before either target changes.
    a <= b; b <= a;
    $display("before nba a=%b b=%b", a, b);
    $strobe("strobe t=%0t a=%b b=%b", $time, a, b);
    #0 $display("after #0  a=%b b=%b", a, b);
    #1 $display("t=%0t a=%b b=%b", $time, a, b);
    // 9.7.7: the value is taken now, the assignment happens 3 units later.
    q = 4'd1;
    q = #3 q + 4'd1;
    $display("t=%0t q=%0d", $time, q);
    d <= #2 4'd9;
    #1 $display("t=%0t d=%b", $time, d);
    #1 $display("t=%0t d=%0d", $time, d);
  end
  initial begin
    clk = 0;
    repeat (4) #5 clk = ~clk;
  end
  always @(posedge clk) begin
    n = n + 1;
    $display("posedge at %0t", $time);
  end
  initial n = 0;
  initial begin
    @(go) $display("event at %0t", $time);
    wait (n == 2) $display("wait done at %0t", $time);
  end
  initial #7 -> go;
  initial begin : forks
    fork
      #2 $display("fork a at %0t", $time);
      #1 $display("fork b at %0t", $time);
      begin : slow
        #30 $display("never printed");
      end
      #12 disable slow;
    join
    $display("joined at %0t", $time);
  end
endmodule
