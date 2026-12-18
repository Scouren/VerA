//@ check: run
// Compiled to a native program (`--emit=exe`, src/backend/digital_codegen.cpp): the program
// prints what `vamsc --run` prints (four-state, event-driven; the golden is the run's).
// `<=` reads the old values (two registers swap); `=` takes effect at once.
module swap(clk, p, q, x, y);
  input clk;
  output p, q, x, y;
  reg p, q, x, y;
  initial begin
    p = 1;
    q = 0;
    x = 1;
    y = 0;
  end
  always @(posedge clk) begin
    p <= q;
    q <= p;
  end
  always @(posedge clk) begin
    x = y;
    y = x;
  end
endmodule

// The testbench: the stimulus the cycle-based executable once took on its command line,
// one step per time unit; $strobe prints every signal at the end of each step.
module tb;
  reg clk;
  wire p, q, x, y;
  swap dut(.clk(clk), .p(p), .q(q), .x(x), .y(y));
  initial begin
    clk = 0;
    #1 ;
    #1 clk = 1;
    #1 clk = 0;
    #1 clk = 1;
    #1 clk = 0;
    #1 clk = 1;
    #1 $finish;
  end
  always @(clk or p or q or x or y) $strobe("t=%0t clk=%b p=%b q=%b x=%b y=%b", $time, clk, p, q, x, y);
endmodule
