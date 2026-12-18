//@ args: --emit=rtlil
// Statement order inside one process. RTLIL applies the assigns of a case before its
// switches whatever the order in the text, so the order of the source is carried by
// which temporary each statement reads and writes:
//   p   a default, then an `if` that overrides it:     p = a ? b : c
//   q   an `if`, then an unconditional assignment:      q = d (the `if` is dead)
//   r   two `if`s in a row, the second wins:            r = b ? d : (a ? c : r)
//   s   nested `if`s, no `else` on the outer one:       s = a ? (b ? c : d) : s
// cosim: a=1 b=1 c=1 : clk=1 : clk=0 b=0 d=1 : clk=1 : clk=0 a=0 c=0 : clk=1 : clk=0 b=1 d=0 : clk=1
module sequence(clk, a, b, c, d, p, q, r, s);
  input clk, a, b, c, d;
  output p, q, r, s;
  reg p, q, r, s;
  always @(posedge clk) begin
    p <= c;
    if (a) p <= b;
    if (a) q <= b;
    q <= d;
    if (a) r <= c;
    if (b) r <= d;
    if (a) begin
      if (b)
        s <= c;
      else
        s <= d;
    end
  end
endmodule
