//@ check: run
// Compiled to a native program (`--emit=exe`, src/backend/digital_codegen.cpp): the program
// prints what `vamsc --run` prints (four-state, event-driven; the golden is the run's).
// A register that is itself a clock (`half` clocks `quarter`), an asynchronous active-low
// reset (two events in one list) and a negedge process; uninitialised registers stay x.
module divider(clk, rst_n, half, quarter, slow);
  input clk, rst_n;
  output half, quarter, slow;
  reg half, quarter, slow;
  always @(posedge clk) half <= ~half;
  always @(posedge half or negedge rst_n) begin
    if (!rst_n)
      quarter <= 0;
    else
      quarter <= ~quarter;
  end
  always @(negedge clk) slow <= half;
endmodule

// The testbench: the stimulus the cycle-based executable once took on its command line,
// one step per time unit; $strobe prints every signal at the end of each step.
module tb;
  reg clk, rst_n;
  wire half, quarter, slow;
  divider dut(.clk(clk), .rst_n(rst_n), .half(half), .quarter(quarter), .slow(slow));
  initial begin
    clk = 0; rst_n = 0;
    #1 rst_n = 1;
    #1 clk = 1;
    #1 clk = 0;
    #1 clk = 1;
    #1 clk = 0;
    #1 clk = 1;
    #1 clk = 0;
    #1 clk = 1;
    #1 rst_n = 0;
    #1 rst_n = 1; clk = 0;
    #1 clk = 1;
    #1 $finish;
  end
  always @(clk or rst_n or half or quarter or slow) $strobe("t=%0t clk=%b rst_n=%b half=%b quarter=%b slow=%b", $time, clk, rst_n, half, quarter, slow);
endmodule
