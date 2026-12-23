//@ args: --emit=rtlil
// cosim: none
// Left out with a warning, each kind once per module; warnings where the netlist may differ.
`timescale 1ns/1ps
module ignored(input clk, a, b, output y, z, output reg q, r, s, output reg l);
  reg old;
  assign #1 y = a & b;
  and #(2, 3) (z, a, b);
  specify (a => y) = 2; endspecify
  always @(posedge clk) q <= #1 a;
  always @(posedge clk) begin
    r <= #1 b;
    $display("%b", r);
    if (a) $finish;
  end
  always @(a) s = a & b;                         // b is missing
  always @(posedge clk) old = a;
  always @(posedge clk) l <= old;                // a race
  function f(input c);
    reg t;
    begin
      if (c) t = 1;
      f = t;                                     // an old value when c is 0
    end
  endfunction
  function g(input c);
    g = c ^ b;                                   // reads b beside its argument
  endfunction
  assign w2 = g(a);
  assign w = f(a) ^ (b === 1'bx);
endmodule
