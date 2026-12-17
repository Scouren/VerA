//@ check: run
//@ run: a=1 : b=1 : a=0 : b=0 sel=1 : a=1
// Combinational processes are sorted by dependency at compile time, not evaluated in
// source order and not through an event queue: here every stage is written before the
// one that feeds it, and one eval per step must still settle the whole chain.
module chain(a, b, sel, y);
  input a, b, sel;
  output y;
  wire n1, n2, n3;
  reg y;
  always @(n3 or sel or a) begin
    if (sel)
      y = a;
    else
      y = n3;
  end
  assign n3 = ~n2;
  assign n2 = n1 ^ b;
  assign n1 = a & b;
endmodule
