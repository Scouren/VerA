//@ args: --emit=rtlil
// cosim: clean
// User-defined primitives: a table of logic ($lut), a latch, flip-flops with set and reset,
// one that looks at its own state.
primitive mux21(y, a, b, s);
  output y; input a, b, s;
  table 0 ? 0 : 0; 1 ? 0 : 1; ? 0 1 : 0; ? 1 1 : 1; 0 0 x : 0; 1 1 x : 1; endtable
endprimitive
primitive lat(q, g, d);
  output q; reg q; input g, d;
  initial q = 1'b0;
  table 1 0 : ? : 0; 1 1 : ? : 1; 0 ? : ? : -; endtable
endprimitive
primitive dffr(q, c, d, r);
  output q; reg q; input c, d, r;
  initial q = 1'b1;
  table
    (01) 0 0 : ? : 0; (01) 1 0 : ? : 1;
    ? ? 1 : ? : 0;
    (?0) ? 0 : ? : -; ? * 0 : ? : -; ? ? (?0) : ? : -; (1x) ? 0 : ? : -; (0x) ? 0 : ? : -; (x1) ? 0 : ? : -;
  endtable
endprimitive
primitive jk(q, c, j, k);
  output q; reg q; input c, j, k;
  initial q = 1'b0;
  table
    f 0 0 : ? : -; f 0 1 : ? : 0; f 1 0 : ? : 1; f 1 1 : 0 : 1; f 1 1 : 1 : 0;
    r ? ? : ? : -; ? * ? : ? : -; ? ? * : ? : -;
  endtable
endprimitive
module primitives(input a, b, s, c, r, output y, l, q, t);
  mux21 (y, a, b, s);
  lat (l, s, a);
  dffr #(1) f(q, c, a, r);
  jk (t, c, a, b);
endmodule
