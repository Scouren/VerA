//@ args: --run --std=1364-2005
// `<=` in an `always @*` writes after everything that is active then (11.3): logic that keeps a value (a latch, a list that
// leaves something out, a function that reads more than its arguments) has taken the value from before, and keeps it.
module tb;
  reg [3:0] a, sel, d, z, s, q;
  reg en, g;
  function [3:0] f(input [3:0] x); f = x ^ z; endfunction
  wire [3:0] w = f(sel);
  always @* z <= a + 1;
  always @(sel) s = z;
  always @* g <= en;
  always @* if (g) q = d;
  task show; #1 $display("z %h s %h w %h g %b q %h", z, s, w, g, q); endtask
  initial begin
    #1 a = 1; sel = 0; en = 1; d = 3; show;   // z was x: s and w are x
    a = 5; sel = 1; show;                     // z was 2: s = 2, w = 1 ^ 2
    sel = 2; show;                            // z is 6
    en = 0; d = 7; show;                      // the latch is open until g falls: 7
    d = 1; show;
    en = 1; d = 9; show;
  end
endmodule
