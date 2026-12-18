//@ args: --run
// Nets and their drivers (IEEE 1364-2005 clauses 4, 6 and 7): continuous assignments
// with inertial delays, resolution of several drivers on wire, wand, wor, tri0 and tri1,
// drive strengths and %v, built-in gates.
`timescale 1ns/1ns
module top;
  reg a, b, en;
  wire w, y, g_and, g_nor, g_buf, t0, t1, pulled;
  wand wa;
  wor wo;
  tri0 lo;
  tri1 hi;
  wire (weak0, weak1) weak = a;
  wire [3:0] bus;
  assign w = a;
  assign w = b;                 // two strong drivers: equal values stand, others give x
  assign wa = a, wa = b;
  assign wo = a, wo = b;
  assign #3 y = a;              // 6.1.3: a pulse shorter than the delay does not pass
  assign bus = en ? {a, b, a, b} : 4'bz;
  assign weak = b;              // the strong driver wins over the weak one
  and (g_and, a, b);
  nor (g_nor, a, b);
  bufif1 (g_buf, a, en);
  pullup (pulled);
  initial begin
    a = 0; b = 0; en = 0;
    #1 $display("t=%0t w=%b wa=%b wo=%b lo=%b hi=%b bus=%b", $time, w, wa, wo, lo, hi, bus);
    $display("gates and=%b nor=%b bufif1=%b pulled=%b %v %v", g_and, g_nor, g_buf, pulled, pulled, g_buf);
    a = 1;
    #1 $display("t=%0t w=%b wa=%b wo=%b weak=%b %v", $time, w, wa, wo, weak, weak);
    en = 1;
    #1 $display("t=%0t bus=%b bufif1=%b %v", $time, bus, g_buf, g_buf);
    b = 1;
    #1 $display("t=%0t w=%b and=%b nor=%b y=%b", $time, w, g_and, g_nor, y);
    #5 $display("t=%0t y=%b", $time, y);
    a = 0;
    #1 a = 1;                   // a 1 ns low pulse: filtered by the 3 ns delay
    #5 $display("t=%0t y=%b", $time, y);
  end
endmodule
