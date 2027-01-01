//@ dump: ast
// IEEE 1364-2005 A.5 (UDPs: a row of the table is kept as its token range), A.7
// (specify blocks and timing checks), A.1.5 (configurations).
primitive mux (output o, input s, a, b);
  table
    0 1 ? : 1;
    0 0 ? : 0;
    1?1:1;
    1?0:0;
  endtable
endprimitive

primitive dff (q, clk, d);
  output q;
  reg q;
  input clk, d;
  initial q = 1'b0;
  table
    (01) 0 : ? : 0;
    r    1 : ? : 1;
    (?0) ? : ? : -;
    ?    * : ? : -;
  endtable
endprimitive

module timing (input clk, d, en, output q, output [1:0] o);
  reg notifier;
  specify
    specparam tsu = 1, th = 2, PATHPULSE$clk$q = (1, 2);
    (clk => q) = 3;
    (clk, d *> q, o) = (1, 2);
    (d + => q) = 1:2:3;
    (posedge clk => (q +: d)) = (1, 2, 3);
    (negedge clk *> (o : d)) = 4;
    if (en) (d => q) = 5;
    ifnone (d => q) = 6;
    pulsestyle_ondetect q;
    showcancelled q, o[0];
    $setup(d, posedge clk, tsu);
    $hold(posedge clk &&& en, d, th, notifier);
    $setuphold(posedge clk, d, tsu, th, notifier, , , dclk, dd);
    $width(negedge clk, 1, 0);
    $recrem(posedge clk, edge [01, x1] d &&& (en == 1'b1), 1, 2);
  endspecify
endmodule

config cfg;
  design work.top other;
  default liblist rtl gate;
  instance top.u1 liblist gate;
  instance top.u2 use work.alt;
  cell lib.adder use gate.adder:config;
  cell mem liblist rtl;
endconfig
