//@ args: --emit=rtlil
//@ exit: 1
// An event list with an edge and a plain signal is neither a clocked process nor a
// combinational one.
module m(clk, en, d, q);
  input clk, en, d;
  output q;
  reg q;
  always @(posedge clk or en) q <= d;
endmodule
