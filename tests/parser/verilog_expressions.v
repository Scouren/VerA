//@ dump: ast
// IEEE 1364-2005 A.8 and Table 5-4: every operator with its precedence, left to right
// except ?:; numbers; concatenation and replication; selects; hierarchical names; calls.
module exprs;
  wire [7:0] a, b, c;
  wire [7:0] m [0:3];
  wire y01 = a || b && c | a ^ b & c == a < b << c + a * b ** c;
  wire y02 = a ** b ** c;
  wire y03 = a - b - c;
  wire y04 = a ? b : c ? a : b;
  wire y05 = a === b !== c ~^ a ^~ b;
  wire y06 = a >>> 1 <<< 2 >> 3 << 4;
  wire y07 = &a | ~&b ^ |c & ~|a ^ ^b | ~^c | ^~a;
  wire y08 = -a + !b - ~c + +a;
  wire y09 = a &&& b;
  wire y10 = a <+ b;
  wire [7:0] n1 = 8'hFF + 'b1x0z + 4 'sd 3 + 16'hdead_beef + 'dz + 12 + 1.5 + 2.0e-3 + 1_000;
  wire [7:0] n2 = {a, b[3:0], {2{c}}, {{2'b10}{a[0]}}, "str"};
  wire [7:0] n3 = a[3] + a[7:4] + a[0 +: 4] + a[7 -: 4] + m[1][2] + m[2][3:0];
  wire [7:0] n4 = exprs.a + top.u1.sig[2] + f(a, b) + top.u1.g(c) + $clog2(8) + $time + $signed(a);
  wire [7:0] n5 = (a + b) * (1:2:3) + f (* note *) (a);
  wire [7:0] n6 = a + (* op_attr = 1 *) b;
endmodule
