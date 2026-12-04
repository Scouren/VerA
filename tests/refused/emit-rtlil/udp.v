// --emit-rtlil: a user-defined primitive --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 8
//! reject E1201
primitive p(o, i);
  output o;
  input i;
  table
    0 : 1;
    1 : 0;
  endtable
endprimitive
module m(input a, output y);
  p u(y, a);
endmodule
