//@ check: run
// Compiled to a native program (`--emit=exe`, src/backend/digital_codegen.cpp): the program
// prints what `vamsc --run` prints (four-state, event-driven; the golden is the run's).
// Full adder, comparisons, logical and conditional operators, division by a signal that
// may be zero (x) on four-state values.
module arith(a, b, c, sum, carry, eq, any, pick, quot);
  input a, b, c;
  output sum, carry, eq, any, pick, quot;
  wire sum, carry, eq, any, pick, quot;
  assign sum = a + b + c;
  assign carry = (a + b + c) > 1;
  assign eq = a == b;
  assign any = a || b || !c;
  assign pick = c ? a : b;
  assign quot = (a + b) / c;
endmodule

// The testbench: the stimulus the cycle-based executable once took on its command line,
// one step per time unit; $strobe prints every signal at the end of each step.
module tb;
  reg a, b, c;
  wire sum, carry, eq, any, pick, quot;
  arith dut(.a(a), .b(b), .c(c), .sum(sum), .carry(carry), .eq(eq), .any(any), .pick(pick), .quot(quot));
  initial begin
    a = 0; b = 0; c = 0;
    #1 a = 1; b = 1;
    #1 c = 1;
    #1 a = 0;
    #1 b = 0; c = 0;
    #1 $finish;
  end
  always @(a or b or c or sum or carry or eq or any or pick or quot) $strobe("t=%0t a=%b b=%b c=%b sum=%b carry=%b eq=%b any=%b pick=%b quot=%b", $time, a, b, c, sum, carry, eq, any, pick, quot);
endmodule
