//@ args: --run --std=1364-2005 -v tests/run/ieee1364_lib/v.lv -y tests/run/ieee1364_lib/y +libext+.vy+.vg
// Libraries of files (-v) and directories (-y), as every Verilog tool has them: they give what the
// sources do not define, no top-level module, and what their own cells need.
module top;
  from_v a();
  from_y b();
  mine c();
  initial $display("%s %s %s %s", a.L, b.L, b.n.L, c.L);
endmodule
module mine; localparam [15:0] L = "me"; endmodule
