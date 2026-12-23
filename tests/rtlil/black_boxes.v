//@ args: --emit=rtlil
// cosim: none (no-definition)
// Modules marked as black boxes keep their ports and parameters and lose their contents; an
// instance of a module nobody defines is a cell by its name.
(* blackbox *) module pll #(parameter DIV = 2, parameter MODE = "FAST") (input ref, output out);
  assign out = ref;
endmodule
module black_boxes(input clk, input [3:0] a, output fast, output [3:0] y, output c);
  pll #(.DIV(5)) p(.ref(clk), .out(fast));
  pll q(.ref(clk));
  LUT4 #(.INIT(16'h8000), .NAME("x")) l(.I(a), .O(y[0]));
  HARD #(1, 2) h(a[0], implied, y[3:1]);
  assign c = implied;
endmodule
