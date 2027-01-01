//@ revisions: order given one cell design
//@[order] args: --run --std=1364-2005 --libmap=tests/run/ieee1364_lib/lib.map tests/run/ieee1364_lib/b.lv tests/run/ieee1364_lib/a.lv tests/run/ieee1364_lib/c.lv --top=top
//@[given] args: --run --std=1364-2005 --libmap=tests/run/ieee1364_lib/lib.map tests/run/ieee1364_lib/b.lv tests/run/ieee1364_lib/a.lv tests/run/ieee1364_lib/c.lv --top=top -L C -L B
//@[one] args: --run --std=1364-2005 --libmap=tests/run/ieee1364_lib/lib.map tests/run/ieee1364_lib/b.lv tests/run/ieee1364_lib/a.lv tests/run/ieee1364_lib/c.lv --top=work.top --liblist=B
//@[cell] args: --run --std=1364-2005 --libmap=tests/run/ieee1364_lib/lib.map tests/run/ieee1364_lib/b.lv tests/run/ieee1364_lib/a.lv --top=conf:config
//@[design] args: --run --std=1364-2005 --libmap=tests/run/ieee1364_lib/lib.map tests/run/ieee1364_lib/b.lv tests/run/ieee1364_lib/a.lv --top=work.conf
// IEEE 1364-2005 13.5.1 and 13.7.1: without a configuration the libraries are searched in the order the
// map declares them (A before B before C, whatever the order of the files), or in the order given.
module top;
  leaf l();
  mid m();
  initial $display("%s %s %s %l", l.L, m.L, m.x.L);
endmodule
config conf;
  design top;
  default liblist B;
  cell mid liblist A;
endconfig
