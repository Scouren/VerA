//@ args: --emit=rtlil
// Blocking and non-blocking assignment in clocked processes.
//   p, q   `<=`: both right-hand sides read the registers as they were.
//   t, u   `=`: a later statement reads what an earlier one assigned, so `u` gets the
//          new `t`, through the temporary of the `if` that may have inverted it.
//   v, w   both on one signal: `w` reads the `v` assigned with `=`; `v` itself ends as
//          `b` where the `<=` ran and as that blocking value elsewhere.
// cosim: a=1 b=1 : clk=1 : clk=0 en=1 : clk=1 : clk=0 a=0 : clk=1 : clk=0 b=0 en=0 : clk=1
module blocking(clk, a, b, en, p, q, t, u, v, w);
  input clk, a, b, en;
  output p, q, t, u, v, w;
  reg p, q, t, u, v, w;
  always @(posedge clk) begin
    p <= q ^ a;
    q <= p;
  end
  always @(posedge clk) begin
    t = a & b;
    if (en) t = ~t;
    u = t;
  end
  always @(posedge clk) begin
    v = a;
    w <= v;
    if (en) v <= b;
  end
endmodule
