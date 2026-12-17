//@ check: run
//@ run: s=1 : s=0 : r=1 : r=0 : s=1 : s=0
// Cross-coupled NOR gates: a combinational loop. It cannot be ordered, so the two
// assignments are iterated until no signal changes (bounded, in case a loop oscillates).
// Set, hold, reset, hold, set, hold.
module srlatch(s, r, q, qn);
  input s, r;
  output q, qn;
  wire q, qn;
  assign q = ~(r | qn);
  assign qn = ~(s | q);
endmodule
