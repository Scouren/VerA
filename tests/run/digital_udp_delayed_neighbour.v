//@ args: --run
// The flip-flops of a cell library (primitives) on the clock of a register with a delay, and somebody who waits for the data. A cell takes the
// data of before the edge, once: a second look at the same edge, when the data has changed behind it, takes the new one. (The reset comes from
// a register, so it is x at first, and a change of the data counts for the cell's table.)
`timescale 1ns/1ns
primitive dff(q, d, c, rn); output q; reg q; input d, c, rn;
  table 0 r 1 : ? : 0; 1 r 1 : ? : 1; ? ? 0 : ? : 0; * b 1 : ? : -; ? f 1 : ? : -; ? b p : ? : -; endtable
endprimitive
module dut(input clk, input rn, input [7:0] s, output [7:0] q, output reg r);
  reg rs;
  always @(posedge clk) r <= #1 s[3];
  always @(posedge clk) rs <= rn;
  dff c0(q[0], s[0], clk, rs), c1(q[1], s[1], clk, rs), c2(q[2], s[2], clk, rs), c3(q[3], s[3], clk, rs),
      c4(q[4], s[4], clk, rs), c5(q[5], s[5], clk, rs), c6(q[6], s[6], clk, rs), c7(q[7], s[7], clk, rs);
endmodule
module digital_udp_delayed_neighbour;
  reg clk = 0, rn = 0; reg [7:0] s = 8'h5b, before; wire [7:0] q; wire r; integer i, good = 0, bad = 0, seen = 0;
  dut u(clk, rn, s, q, r);
  always @(posedge clk) s <= {s[6:0], s[7] ^ s[5] ^ s[4] ^ s[3]};
  always @(s) if (rn) seen = seen + 1;
  initial begin
    repeat (2) begin #8 clk = 1; #8 clk = 0; end
    rn = 1;
    #8 clk = 1; #8 clk = 0;
    for (i = 0; i < 200; i = i + 1) begin
      #8 before = s; clk = 1; #8 clk = 0;
      if (q === before && r === before[3]) good = good + 1; else begin bad = bad + 1; $display("%0t: %b, not %b", $time, q, before); end
    end
    $display("%0d good %0d bad, %0d changes of the data", good, bad, seen);
    $finish;
  end
endmodule
