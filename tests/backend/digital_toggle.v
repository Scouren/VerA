//@ check: run
// Compiled to a native program (`--emit=exe`, src/backend/digital_codegen.cpp): the program
// prints what `vamsc --run` prints (four-state, event-driven; the golden is the run's).
// A clocked process and a continuous assignment: q toggles while en is 1, rst clears it.
module toggle(clk, rst, en, q, both);
  input clk, rst, en;
  output q, both;
  reg q;
  wire both;
  assign both = q & en;
  always @(posedge clk) begin
    if (rst)
      q <= 0;
    else if (en)
      q <= ~q;
  end
endmodule

// The testbench: the stimulus the cycle-based executable once took on its command line,
// one step per time unit; $strobe prints every signal at the end of each step.
module tb;
  reg clk, rst, en;
  wire q, both;
  toggle dut(.clk(clk), .rst(rst), .en(en), .q(q), .both(both));
  initial begin
    clk = 0; rst = 0; en = 0;
    #1 en = 1;
    #1 clk = 1;
    #1 clk = 0;
    #1 clk = 1;
    #1 clk = 0; en = 0;
    #1 clk = 1;
    #1 rst = 1; clk = 0;
    #1 clk = 1;
    #1 rst = 0; en = 1; clk = 0;
    #1 clk = 1;
    #1 $finish;
  end
  always @(clk or rst or en or q or both) $strobe("t=%0t clk=%b rst=%b en=%b q=%b both=%b", $time, clk, rst, en, q, both);
endmodule
