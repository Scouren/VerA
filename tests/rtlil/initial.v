//@ args: --emit=rtlil
// `initial` is evaluated by the compiler and leaves `init` attributes: q = 1; t = !q
// reads the q assigned just above, so t = 0; the condition is then known and only its
// else arm counts, r = 1; k = 1. `k` and `t` are never assigned again: they are wires
// with an initial value and no driver.
// cosim: : clk=1 : clk=0 d=1 : clk=1 : clk=0 d=0 : clk=1 : clk=0 : clk=1
module with_initial(clk, d, q, r, k);
  input clk, d;
  output q, r, k;
  reg q, r, k, t;
  initial begin
    q = 1;
    t = !q;
    if (t)
      r = 0;
    else
      r <= 1;
    k = 1;
  end
  always @(posedge clk) begin
    q <= d;
    r <= q;
  end
endmodule
