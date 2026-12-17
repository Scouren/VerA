//@ args: --emit=rtlil
//@ exit: 1
// An initial value must be a constant. `d` is an input, and `q` is only assigned with
// `<=`, which lands when the block ends: neither has a known value where it is read.
module m(clk, d, q, r, s);
  input clk, d;
  output q, r, s;
  reg q, r, s;
  initial r = d;
  initial begin
    q <= 1;
    s = q;
  end
  always @(posedge clk) q <= d;
endmodule
