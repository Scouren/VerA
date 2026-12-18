//@ check: run
// Compiled to a native program (`--emit=exe`, src/backend/digital_codegen.cpp): the program
// prints what `vamsc --run` prints (four-state, event-driven; the golden is the run's).
// Cross-coupled NOR gates: a combinational loop settled by the event queue.
module srlatch(s, r, q, qn);
  input s, r;
  output q, qn;
  wire q, qn;
  assign q = ~(r | qn);
  assign qn = ~(s | q);
endmodule

// The testbench: the stimulus the cycle-based executable once took on its command line,
// one step per time unit; $strobe prints every signal at the end of each step.
module tb;
  reg s, r;
  wire q, qn;
  srlatch dut(.s(s), .r(r), .q(q), .qn(qn));
  initial begin
    s = 0; r = 0;
    #1 s = 1;
    #1 s = 0;
    #1 r = 1;
    #1 r = 0;
    #1 s = 1;
    #1 s = 0;
    #1 $finish;
  end
  always @(s or r or q or qn) $strobe("t=%0t s=%b r=%b q=%b qn=%b", $time, s, r, q, qn);
endmodule
