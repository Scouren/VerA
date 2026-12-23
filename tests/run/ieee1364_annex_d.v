//@ args: --run --std=1364-2005
// IEEE 1364-2005 Annex D (informative): the delay modes and the defaults of a trireg net.
`timescale 1ns/100ps
// Every module: a gate of 3, an assignment of 0, a net delay of 2, a path of 7, a check.
`define BODY(NAME) \
module NAME(input a, output y, z, m); \
  reg bad; \
  wire g; \
  wire #2 n; \
  buf #3 (g, a); \
  buf (y, g); \
  assign #0 z = a; \
  assign n = a; \
  assign m = n; \
  specify \
    (a => y) = 7; \
    $width(posedge a, 5, 0, bad); \
  endspecify \
  initial bad = 0; \
  always @(bad) if ($realtime > 0) $display("%0.1f %m width", $realtime); \
  always @(y) if ($realtime > 0) $display("%0.1f %m y=%b", $realtime, y); \
  always @(z) if ($realtime > 0) $display("%0.1f %m z=%b", $realtime, z); \
  always @(n) if ($realtime > 0) $display("%0.1f %m n=%b", $realtime, n); \
endmodule
`BODY(none)
`delay_mode_path
`BODY(path)
`delay_mode_distributed
`BODY(distributed)
`delay_mode_unit
`BODY(unit)
`delay_mode_zero
`BODY(zero)
`delay_mode_path
module pathless(input a, output y);   // no module path: its own delays stay
  buf #3 (y, a);
  always @(y) if ($realtime > 0) $display("%0.1f %m y=%b", $realtime, y);
endmodule
`resetall
`timescale 1ns/100ps
`default_decay_time 20
`default_trireg_strength 0
module store(input d, en);
  trireg q;                      // decays 20 after the driver goes
  trireg (large) #(0, 0, 9) own; // its own time and strength
  trireg #1 late;                // delayed by 1, decays 20 after
  bufif1 (q, d, en);
  bufif1 (own, d, en);
  bufif1 (late, d, en);
  initial #95 $display("strengths %v %v", q, own);
  always @(q) if ($time > 90) $display("%0.1f %m q=%b", $realtime, q);
  always @(own) if ($time > 90) $display("%0.1f %m own=%b", $realtime, own);
  always @(late) if ($time > 90) $display("%0.1f %m late=%b", $realtime, late);
endmodule
`default_decay_time infinite
module keep(input d, en);
  trireg q;
  bufif1 (q, d, en);
  initial #400 $display("%m q=%b", q);
endmodule
module top;
  reg a, d, en;
  none m0(a, , , );
  path m1(a, , , );
  distributed m2(a, , , );
  unit m3(a, , , );
  zero m4(a, , , );
  pathless m5(a, );
  store s(d, en);
  keep k(d, en);
  initial begin
    a = 0; d = 1; en = 1;
    #20 a = 1;
    #2.5 a = 0;     // too short a pulse for $width
    #20 a = 1;
    #52 en = 0;     // at 94.5
  end
endmodule
