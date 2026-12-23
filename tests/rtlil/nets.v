//@ args: --emit=rtlil
// cosim: clean
// Nets with several drivers: tristate buffers, pulls and strengths, wired logic, supplies.
module nets(input [2:0] en, input [3:0] a, b, c, output [3:0] bus, output tri1 [3:0] up, output tri0 [3:0] down, output [3:0] weak, output wand [3:0] both, output wor [3:0] any, output hi, lo, output [1:0] od, output one, output [2:0] some);
  assign bus = en[0] ? a : 4'bz;                 // $tribuf
  assign bus = en[0] ? 4'bz : b;
  assign up = en[1] ? a : 4'bz;                  // all drivers are here: a multiplexer
  assign down = en[1] ? b : 4'bz;
  assign weak = en[2] ? c : 4'bz;
  assign (weak1, weak0) weak = 4'b0101;
  assign both = a, both = b, both = c;
  assign any = a;
  assign any = b;
  supply1 vdd;
  supply0 gnd;
  assign hi = vdd, lo = gnd;
  assign (strong0, highz1) od = {a[0], b[0]};    // open drain
  pullup (od[0]), (od[1]);
  pullup p(one);
  assign some = {a[0], en[0] ? b[0] : 1'bz, 1'b1};  // one bit of three may be off
endmodule
