//@ args: --emit=rtlil
// cosim: clean
// Gate and switch primitives, arrays of them, terminals that declare a net.
module gates(input a, b, c, input [3:0] v, output [5:0] y, output t0, t1, t2, t3, output [1:0] bufs, output [3:0] arr, output n, p, m, output z);
  and g0(y[0], a, b, c);
  nand (y[1], a, b), (y[2], b, c);
  or #(1) (y[3], a, b, c);
  xor (y[4], a, b, c);
  xnor (y[5], a, b, c);
  not (bufs[0], bufs[1], a);
  bufif1 (t0, a, b);
  bufif0 (t1, a, b);
  notif1 (t2, a, b);
  notif0 (t3, a, b);
  nor each[3:0] (arr, v, {4{c}});
  nmos (n, a, b);
  rpmos (p, a, b);
  cmos (m, a, b, c);
  buf (implied, a);
  assign z = implied;
endmodule
