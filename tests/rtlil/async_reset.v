//@ args: --emit=rtlil
// Asynchronous reset: a second edge in the event list becomes a second sync rule with
// the same updates, and the `if` on the reset stays the only switch at the top of the
// process, which is the shape Yosys's `proc_arst` recognises. `q` has an active-low
// reset (the condition is a $logic_not of the reset), `r` an active-high set.
// cosim: rst_n=1 en=1 d=1 : clk=1 : clk=0 : rst_n=0 : clk=1 : rst_n=1 clk=0 : clk=1 : clr=1 : clr=0 clk=0 : clk=1
module async_reset(clk, rst_n, clr, en, d, q, r);
  input clk, rst_n, clr, en, d;
  output q, r;
  reg q, r;
  always @(posedge clk or negedge rst_n) begin
    if (!rst_n)
      q <= 0;
    else if (en)
      q <= d;
  end
  always @(posedge clk or posedge clr) begin
    if (clr)
      r <= 1;
    else
      r <= q;
  end
endmodule
