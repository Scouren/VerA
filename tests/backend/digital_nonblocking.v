//@ check: run
//@ run: : clk=1 : clk=0 : clk=1 : clk=0 : clk=1
// `<=` reads the old values and commits at the end of the step, so two registers swap;
// `=` takes effect at once, so the second assignment sees the first and both end up
// equal. `initial` gives the registers their starting values.
module swap(clk, p, q, x, y);
  input clk;
  output p, q, x, y;
  reg p, q, x, y;
  initial begin
    p = 1;
    q = 0;
    x = 1;
    y = 0;
  end
  always @(posedge clk) begin
    p <= q;
    q <= p;
  end
  always @(posedge clk) begin
    x = y;
    y = x;
  end
endmodule
