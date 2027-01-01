//@ args: --run --std=1364-2005
// IEEE 1364-2005 clause 8 with delays: x from rows that are missing, inertial outputs,
// arrays, an edge from x, and a UDP that drives a net with other drivers.
`timescale 1ns/100ps
primitive mux_x(y, s, a, b);   // no row for s = x: pessimistic
  output y; input s, a, b;
  table 0 0 ? : 0; 0 1 ? : 1; 1 ? 0 : 0; 1 ? 1 : 1; endtable
endprimitive
primitive mux_c(y, s, a, b);   // a = b decides
  output y; input s, a, b;
  table 0 0 ? : 0; 0 1 ? : 1; 1 ? 0 : 0; 1 ? 1 : 1; x 0 0 : 0; x 1 1 : 1; endtable
endprimitive
primitive latch(q, g, d);
  output reg q; input g, d;
  initial q = 1'b1;
  table 1 0 : ? : 0; 1 1 : ? : 1; 0 ? : ? : -; endtable
endprimitive
primitive ff(q, c, d);
  output reg q; input c, d;
  table r 0 : ? : 0; r 1 : ? : 1; (x1) ? : ? : -; f ? : ? : -; ? * : ? : -; endtable
endprimitive
module top;
  integer good, bad;
  reg s, a, b, g, d, c;
  wire yx, yc, q, qf;
  wire [2:0] arr;
  wire bus;
  reg [2:0] as;
  reg en;
  mux_x #(2, 3) (yx, s, a, b);
  mux_c #(2, 3) (yc, s, a, b);
  latch #(2, 4) (q, g, d);
  ff #1 (qf, c, d);
  mux_x #1 m[2:0](arr, as, 1'b0, 1'b1);
  mux_x (pull0, strong1) (bus, s, a, b);
  bufif1 (weak1, strong0) (bus, 1'b0, en);
  task check(input [8*20:1] what, input ok);
    if (ok === 1'b1) good = good + 1;
    else begin bad = bad + 1; $display("BAD %0s at %0t", what, $time); end
  endtask
  initial begin
    good = 0; bad = 0;
    s = 0; a = 0; b = 1; g = 0; d = 0; c = 0; as = 3'b000; en = 0;
    #1 check("initial state", q === 1'b1);            // no delay before the first state (8.5)
    #9 check("0 selected", yx === 1'b0 && yc === 1'b0 && qf === 1'bx);
    s = 1;                 // at 10
    #1.9 check("rise 2", yx === 1'b0);  #0.2 check("rise 2 on", yx === 1'b1 && yc === 1'b1);
    #7.9 s = 1'bx;         // at 20: a != b: x after the smaller delay
    #1.9 check("to x", yx === 1'b1);    #0.2 check("to x on", yx === 1'bx && yc === 1'bx);
    #7.9 a = 1;            // at 30: a == b
    #2.1 check("a == b", yx === 1'bx && yc === 1'b1);
    #7.9 s = 0;            // at 40
    #2.1 check("known", yx === 1'b1);
    #7.9 a = 0; #1 a = 1;  // at 50: a pulse of 1 under a fall delay of 3
    #1 check("pulse", yx === 1'b1);     #3 check("pulse gone", yx === 1'b1);
    #5 g = 1;              // at 60: the latch opens on d = 0
    #3.9 check("latch 4", q === 1'b1);  #0.2 check("latch 4 on", q === 1'b0);
    #5.9 d = 1; #1 g = 0;  // at 70, 71: closed again: 1 is held
    #1.1 check("latched", q === 1'b1);
    #7 d = 0;
    #5 check("holds", q === 1'b1);
    d = 1; #1 c = 1;       // a rising edge
    #1.1 check("edge", qf === 1'b1);
    d = 0; c = 1'bx;       // 1 to x: no row, x
    #1.1 check("no row", qf === 1'bx);
    c = 1;                 // x to 1: the row holds what there is
    #1.1 check("x to 1", qf === 1'bx);
    a = 0; as = 3'b10x;
    #1.1 check("array", arr === 3'b10x);
    s = 0;                 // the primitive's pull 0
    #1 check("pull 0", bus === 1'b0);
    a = 1; en = 1;         // strong 1 against strong 0
    #1 check("contention", bus === 1'bx);
    a = 0;
    #1 check("both 0", bus === 1'b0);
    $display("%0d good %0d bad", good, bad);
  end
endmodule
