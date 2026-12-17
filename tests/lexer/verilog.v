//@ dump: tokens
// The lexical forms of IEEE 1364-2005 beyond the analog subset: based literals (a size
// is the integer literal before one; white space may separate base and digits; only the
// digits of the base belong to the number, so `1'b1?a:b` is `1'b1?` then `a`), escaped
// identifiers, the full operator set, attribute brackets, and the two places where every
// letter and digit is a token of its own: a UDP table and an `edge [...]` descriptor list.
module \bus+index (a, b);
  wire [7:0] w = 8'hFF + 'b1x0z + 4 'sd 12 + 'o 17 + 16'hdead_beef + 'dx + 1'b1?a:b;
  assign c = a <<< 2 >>> 1 << 3 >> 4;
  assign d = a === b !== c ~^ d ^~ e;
  assign e = ~&a ~|b &&& c;
  assign f = {a, {2{b}}} [3 +: 2] [5 -: 1];
  (* keep = 1 *) wire g;
  initial -> ev;
  specify
    (a => b) = 1;
    (a *> b) = 2;
    $setup(d, edge [01, 0x, x1] clk, 3);
  endspecify
endmodule
primitive p(q, c, d);
  output q; input c, d; reg q;
  table
    (01) 0:?:0;
    r1 : ? : 1 ;
    n ? : ? : - ;
    ?* : ? : - ;
  endtable
endprimitive
