//@ args: --run
// User-defined primitives (IEEE 1364-2005 clause 8): a combinational table, an
// edge-sensitive flip-flop with an initial value, and a level-sensitive latch.
primitive mux2(y, s, a, b);
  output y; input s, a, b;
  table
    0 0 ? : 0;  0 1 ? : 1;
    1 ? 0 : 0;  1 ? 1 : 1;
    x 0 0 : 0;  x 1 1 : 1;
  endtable
endprimitive
primitive dff(q, c, d);
  output reg q = 1'b0; input c, d;
  table
    (01) 0 : ? : 0;  (01) 1 : ? : 1;
    (0x) ? : ? : -;  (1x) ? : ? : -;  (10) ? : ? : -;  (x0) ? : ? : -;  (x1) ? : ? : -;
    ? (??) : ? : -;
  endtable
endprimitive
primitive latch(output reg q, input g, d);
  table
    1 0 : ? : 0;  1 1 : ? : 1;  0 ? : ? : -;
  endtable
endprimitive
module top;
  reg s, a, b, c, d, g;
  wire y, q, l;
  mux2 m(y, s, a, b);
  dff #2 f(q, c, d);
  latch t(l, g, d);
  initial begin
    #1 $display("%b %b %b", y, q, l);
    s = 0; a = 1; b = 0; c = 0; d = 1; g = 1;
    #3 $display("%b %b %b", y, q, l);
    s = 1; c = 1;
    #1 $display("%b %b %b", y, q, l);
    #2 $display("%b %b %b", y, q, l);
    g = 0; d = 0; c = 0;
    #3 $display("%b %b %b", y, q, l);
    s = 1'bx; b = 1;
    #1 $display("%b %b %b", y, q, l);
  end
endmodule
