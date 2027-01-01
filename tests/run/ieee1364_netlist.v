//@ args: --run --std=1364-2005 -w
// A gate-level netlist with everything at once: a UDP flip-flop with a notifier (IEEE 1364-2005
// 8, 15.5), module paths (14), SDF paths, wire delays and check limits (16). Times worked out
// by hand: clock at 5, 15, ... with 0.7 of wire to ff2; ff1 1.0 up and 1.2 down, 0.1 of wire to
// g1, which takes 0.3 up and 0.4 down; ff2 0.5 and 0.6.
`timescale 1ns/1ps
primitive p_dff(q, clk, d, n);
  output q; reg q;
  input clk, d, n;
  table
    // clk d n : q : q+
    (01) 0 ? : ? : 0;
    (01) 1 ? : ? : 1;
    (0x) 1 ? : 1 : 1;
    (0x) 0 ? : 0 : 0;
    (?0) ? ? : ? : -;
    (1x) ? ? : ? : -;
    (x1) ? ? : ? : -;
    ?    * ? : ? : -;
    ?    ? * : ? : x;
  endtable
endprimitive
module DFF(output q, input d, clk);
  reg notifier;
  p_dff (q, clk, d, notifier);
  specify
    (posedge clk => (q +: d)) = (0, 0);
    $setuphold(posedge clk, d, 0, 0, notifier);
    $width(posedge clk, 0, 0, notifier);
  endspecify
endmodule
module NAND2(output y, z, input a, b);
  nand (y, a, b);
  and (z, a, b);
  specify
    (a, b *> y) = (0, 0);
    if (b == 1'b1) (a => z) = (0, 0);
    ifnone (a => z) = (0, 0);
  endspecify
endmodule
module top;
  integer good, bad;
  reg ck, d;
  wire q1, y, z, q2;
  DFF ff1(q1, d, ck), ff2(q2, y, ck);
  NAND2 g1(y, z, q1, 1'b1);
  reg [8*8:1] log [0:63];
  realtime at [0:63];
  integer n;
  task see(input real t, input [8*4:1] name, input v);
    reg found; integer i;
    begin
      found = 0;
      for (i = 0; i < n; i = i + 1)
        if (at[i] > t - 0.0005 && at[i] < t + 0.0005 && log[i] === {name, 7'b0, v === 1'b1, 7'b0, v === 1'bx}) found = 1;
      if (found) good = good + 1;
      else begin bad = bad + 1; $display("BAD: no %0s=%b at %0.3f", name, v, t); end
    end
  endtask
  task note(input [8*4:1] name, input v);
    begin at[n] = $realtime; log[n] = {name, 7'b0, v === 1'b1, 7'b0, v === 1'bx}; n = n + 1; end
  endtask
  always @(q1) if ($time >= 5) note("q1", q1);
  always @(y)  if ($time >= 5) note("y", y);
  always @(z)  if ($time >= 5) note("z", z);
  always @(q2) if ($time >= 5) note("q2", q2);
  initial begin ck = 0; forever #5 ck = ~ck; end       // rises at 5, 15, 25, ...
  initial begin
    good = 0; bad = 0; n = 0;
    $sdf_annotate("ieee1364_netlist.sdf");
    d = 0;
    #12 d = 1;
    #13.2 d = 0;       // 25.2: 0.2 after the edge at 25: a hold violation at ff1
    #19.3 d = 1;       // 44.5: exactly the setup time before 45: none
    #0.0;
    #35.5 $display("%0d changes", n);
    see(6.2, "q1", 1'b0);  see(6.6, "y", 1'b1);  see(6.9, "z", 1'b0);   // d = 0 at the edge at 5; z rises and falls in 0.6 after the 0.1 of wire
    see(16.0, "q1", 1'b1); see(16.5, "y", 1'b0); see(16.7, "z", 1'b1);  // d = 1 at 15
    see(16.2, "q2", 1'b1);  // ff2 clocked at 15.7 with y = 1
    see(26.2, "q1", 1'bx);  // the notifier at 25.2; 1 to x is a fall, 1.2 after the clock
    see(26.6, "y", 1'bx);   // 0 to x is a rise: 0.1 of wire and 0.3
    see(26.9, "z", 1'bx);
    see(26.3, "q2", 1'b0);  // 25.7 with y = 0
    see(36.2, "q1", 1'b0);  // d = 0 at 35; x to 0 a fall
    see(36.6, "y", 1'b1);
    see(36.9, "z", 1'b0);
    see(36.2, "q2", 1'bx);  // 35.7 with y = x
    see(46.0, "q1", 1'b1);  // no violation
    see(46.2, "q2", 1'b1);
    $display("%0d good %0d bad", good, bad);
    $finish(0);
  end
endmodule
