//@ check: run
// Compiled to a native program (`--emit=exe`, src/backend/digital_codegen.cpp): the program
// prints what `vamsc --run` prints (four-state, event-driven; the golden is the run's).
// Continuous assignments written before what feeds them, and a process reading the chain.
module chain(a, b, sel, y);
  input a, b, sel;
  output y;
  wire n1, n2, n3;
  reg y;
  always @(n3 or sel or a) begin
    if (sel)
      y = a;
    else
      y = n3;
  end
  assign n3 = ~n2;
  assign n2 = n1 ^ b;
  assign n1 = a & b;
endmodule

// The testbench: the stimulus the cycle-based executable once took on its command line,
// one step per time unit; $strobe prints every signal at the end of each step.
module tb;
  reg a, b, sel;
  wire y;
  chain dut(.a(a), .b(b), .sel(sel), .y(y));
  initial begin
    a = 0; b = 0; sel = 0;
    #1 a = 1;
    #1 b = 1;
    #1 a = 0;
    #1 b = 0; sel = 1;
    #1 a = 1;
    #1 $finish;
  end
  always @(a or b or sel or y) $strobe("t=%0t a=%b b=%b sel=%b y=%b", $time, a, b, sel, y);
endmodule
