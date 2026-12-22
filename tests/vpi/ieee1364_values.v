//@ check: vpi
//@ run: ieee1364_values.c
//@ args: --std=1364-2005
// IEEE 1364-2005 27.9, 27.14, 27.30, 27.32: values in every format, every way to put one, delays.
`timescale 10ns / 1ns
primitive dff(q, c, d);
  output q; reg q; input c, d;
  table r 0 : ? : 0; r 1 : ? : 1; n ? : ? : -; ? * : ? : -; endtable
endprimitive
module cell_m(input i, output o);
  buf b(o, i);
  specify (i => o) = 2; endspecify
endmodule
module top;
  reg [35:0] big; reg [6:0] odd; reg one; integer n; time t; real x; event ev;
  wire (pull0, weak1) weak = one;
  wire strong = one, w, wd;
  wire [2:0] bus = {one, one, one};
  reg c, d, i;
  dff #7 u(w, c, d);
  cell_m m(i, wd);
  nand #(3, 4) g(z, c, d);
  integer evs, inert; initial evs = 0; always @ev evs = evs + 1;
  parameter S = "ab";
  parameter R = 0.1;
  initial begin
    big = 36'hx_z123_4567; odd = 7'b1xz0101; one = 0; n = -5; t = 64'h1_0000_0002; x = -2.5; c = 0; d = 0; i = 0;
    #1 $check_values;
    #1 $check_puts;
    #1 if (w !== 1'b1) $display("BAD: the state put on the primitive: %b", w);
    #10 $check_delayed;
    #1 $check_delays;
    #1 i = 1;
    #0.2 if (wd !== 1'b0) $display("BAD: the path delay was 5: %b", wd);
    #0.4 if (wd !== 1'b1) $display("BAD: the path delay is 5: %b", wd);
    #1 $display("%0d", $count + $count);
    $display("%b %g", $nothing, $nothing_real);
    $finish(0);
  end
endmodule
