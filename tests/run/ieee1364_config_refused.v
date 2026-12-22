//@ check: ui
//@ args: --run --std=1364-2005 --libmap=tests/run/ieee1364_lib/lib.map
//@ exit: 1
// IEEE 1364-2005 clause 13: what a configuration may not say.
`include "ieee1364_lib/a.lv"
`include "ieee1364_lib/b.lv"
`include "ieee1364_lib/c.lv"
config main;
  design work.top;
  default liblist A;
  instance other.u liblist A;               //~ ERROR VA0813
  instance top.u.v.w liblist A;             //~ WARNING VA0815
  cell x.y.z use A.leaf;                    //~ ERROR VA0813
  cell mid use C.sub;
  instance top.m.x liblist B;               //~ ERROR VA0813
  cell leaf use Nowhere.leaf;               //~ ERROR VA0813
  instance top.a use A.nothing;
  instance top.b use A.leaf:config;
  instance top.c use two;
endconfig
config two;
  design work.top work.special;
endconfig
module top;
  mid m();
  only_a a();                               //~ ERROR VA0813
  only_a b();                               //~ ERROR VA0813
  only_a c();                               //~ ERROR VA0813
  special d();                              //~ ERROR VA0813
endmodule
module special; endmodule
module twice; endmodule
module twice; endmodule                     //~ WARNING VA0815
