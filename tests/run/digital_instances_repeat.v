//@ args: --run
// Instances whose bodies are equal but for the count of a `repeat`: they must not share a function.
module m #(parameter N = 1)(); integer n; initial begin n = 0; repeat (N) n = n + 1; #1 $display("%m %0d", n); end endmodule
module top; m #(2) a(); m #(5) b(); endmodule
