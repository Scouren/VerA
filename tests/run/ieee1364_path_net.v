//@ args: --run --std=1364-2005
// IEEE 1364-2005 14.2.1, 14.3.3: a module path delays the net of its destination, for whoever looks
// at it: the module itself, its parent, a hierarchical name; connected or not. A change that no
// source of a path caused has no path delay: none is active before a source has changed.
`timescale 1ns/100ps
module cell_ff(input clk, d, output q, qn);
  reg r;
  always @(posedge clk) r <= d;
  buf (q, r);
  not (qn, q);                        // from the port's own net: after the path delay of q
  specify (posedge clk => (q +: d)) = (4, 6); endspecify
  always @(q) $display("%0.1f %m q=%b", $realtime, q);
endmodule
module quiet(input a, output [1:0] y);
  reg [1:0] r;
  assign y = r;
  specify (a *> y) = 5; endspecify
  initial begin #1 r = 2'b01; #0.1 $display("%0.1f %m y=%b", $realtime, y); #1 r = 2'b10; #5.1 $display("%0.1f %m y=%b", $realtime, y); end
endmodule
module top;
  reg clk, d, a;
  wire q, qn, qn2;
  wire [1:0] y;
  cell_ff u1(clk, d, q, qn);
  cell_ff u2(clk, d, , qn2);          // q is not connected
  quiet u3(a, y);                     // a never changes from x
  quiet u4(1'bx, );
  always @(q)   $display("%0.1f %m q=%b", $realtime, q);
  always @(u2.q) $display("%0.1f %m u2.q=%b", $realtime, u2.q);
  always @(qn)  $display("%0.1f %m qn=%b", $realtime, qn);
  always @(qn2) $display("%0.1f %m qn2=%b", $realtime, qn2);
  initial begin
    clk = 0; d = 1;
    #10 clk = 1; #5 clk = 0; d = 0;
    #5 clk = 1;
    #10 $finish(0);
  end
endmodule
