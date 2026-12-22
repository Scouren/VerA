//@ args: --run --std=1364-2005 --libmap=tests/run/ieee1364_lib/lib.map tests/run/ieee1364_lib/a.lv tests/run/ieee1364_lib/b.lv tests/run/ieee1364_lib/b2.lv tests/run/ieee1364_lib/c.lv tests/run/ieee1364_lib/d_1.lv
// IEEE 1364-2005 clause 13: what each instance is bound to. Every cell has a localparam L that says
// its library and name; the comment of each rule says which cell the clause gives.
config main;
  design top;                          // omitted library: the config's own, work
  default liblist B A;
  instance top.g.u liblist A;          // through a generate block
  instance top.arr liblist A;          // every element of the array
  instance top.l.u liblist C;          // in every iteration
  instance top.arr2 liblist C A;
  cell mid liblist C;                  // C.mid; its instances inherit the list (13.3.1.5)
  instance top.m2 liblist A;           // an instance clause before a cell clause
  instance top.e liblist;              // empty: the library of the parent's cell, work
  instance top.e.x liblist B;
  instance top.o use other2;           // omitted library: the parent cell's, work (13.3.1.6)
  cell B.leaf use work.special;        // only where the search finds B.leaf (13.3.1.4)
  instance top.s use C.sub:config;     // another configuration (13.3.2)
  instance top.t use C.sub;            // `:config` is needed only beside a module of that name
  instance top.p1 liblist A;           // a primitive is a cell too
  cell in_d_wrap use work.in_d_wrap;   // work is not in the list
  instance top.w.d liblist D;
  instance top.x use A.only_a;         // module and cell names differ
endconfig
`define E(n, w) if (n.L !== w) begin $display("BAD %m got=%s want=%s", n.L, w); bad = bad + 1; end else good = good + 1;
module top;
  integer good, bad;
  plain u0(), u1();
  generate if (1) begin : g leaf u(); leaf v(); end endgenerate
  genvar i;
  generate for (i = 0; i < 2; i = i + 1) begin : l leaf u(); plain v(); end endgenerate
  leaf arr[1:0]();
  plain arr2[0:1]();
  mid m1();
  mid m2();
  mid e();
  other o();
  only_a oa();
  anything s(), t();
  plain x();
  from_include fi();
  in_d_wrap w();
  reg a;
  wire q1, q2;
  p p1(q1, a);
  p p2(q2, a);
  initial begin
    good = 0; bad = 0; a = 1;
    `E(u0, "Bp") `E(u1, "Bp") `E(g.u, "Al") `E(g.v, "ws")
    `E(l[0].u, "Cl") `E(l[1].u, "Cl") `E(l[1].v, "Bp")
    `E(arr[0], "Al") `E(arr[1], "Al") `E(arr2[0], "Cp") `E(arr2[1], "Cp")
    `E(m1, "Cm") `E(m1.x, "Cp") `E(m2, "Am") `E(m2.x, "Ap")
    `E(e, "wm") `E(e.x, "Bp") `E(e.y, "wp")
    `E(o, "w2") `E(oa, "Ao") `E(x, "Ao")
    `E(s, "Cm") `E(s.x, "Ap") `E(s.y, "Bp") `E(t.y, "Bp")
    `E(fi, "Bi") `E(w.d, "D1")
    #1 if (q1 !== 1 || q2 !== 0) begin $display("BAD primitives %b %b", q1, q2); bad = bad + 1; end else good = good + 1;
    $display("%0d good %0d bad", good, bad);
  end
endmodule
module in_d_wrap; in_d d(); endmodule
module special; localparam [15:0] L = "ws"; endmodule
module mid; localparam [15:0] L = "wm"; plain x(); plain y(); endmodule
module plain; localparam [15:0] L = "wp"; endmodule
module other2; localparam [15:0] L = "w2"; endmodule
