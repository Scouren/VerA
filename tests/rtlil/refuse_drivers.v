//@ args: --emit=rtlil
//@ exit: 1
// One driver per signal: `q` is assigned by two processes, `y` by an `assign` and an
// instance output, and `d` is an input that the module drives itself.
module inv(a, y);
  input a;
  output y;
  assign y = ~a;
endmodule
module m(clk, rst, d, q, y);
  input clk, rst, d;
  output q, y;
  reg q;
  wire y;
  always @(posedge clk) q <= d;
  always @(posedge rst) q <= 0;
  assign y = q;
  inv u(q, y);
  assign d = y;
endmodule
