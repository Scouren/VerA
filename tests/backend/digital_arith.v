//@ check: run
//@ run: a=1 b=1 : c=1 : a=0 : b=0 c=0
// Expressions are evaluated on two-state 32-bit integers and a write keeps bit 0:
// sum is a ^ b ^ c, carry is the majority, and comparisons, logical operators, the
// conditional operator and division by a signal that may be zero (which yields 0) all
// go through the same code in the single-instance and the SIMD batch kernel.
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
