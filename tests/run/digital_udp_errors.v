//@ args: --run
// Rules of IEEE 1364-2005 clause 8 on user-defined primitives.
primitive two_out(q1, q2, a);   //~ ERROR VA0816
  output q1, q2;
  input a;
  table 0 : 1; 1 : 0; endtable
endprimitive
primitive conflict(q, a);
  output q; input a;
  table
    0 : 1;
    ? : 0;   //~ ERROR VA0816
  endtable
endprimitive
primitive comb_edge(q, a);
  output q; input a;
  table
    r : 1;   //~ ERROR VA0816
  endtable
endprimitive
primitive no_reg(q, a, b);
  output q; input a, b;
  table
    0 1 : ? : 1;   //~ ERROR VA0816
  endtable
endprimitive
module top;
endmodule
