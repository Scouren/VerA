//@ args: --run
// Who reads the output of a cell without a delay (a primitive) in the time step of its edge, woken by a `<=`: each kind of reader of Kernel::settleCells
// has to find it new, over logic that is evaluated by events because somebody watches it. Three chains: a cell and two buffers; two cells, the second
// 0.1 ns behind the first; a cell and a gate with a delay, whose output is not there yet.
`timescale 1ns/1ps
primitive dff_p(q, d, c, r); output q; reg q; input d, c, r;
  table ? ? 1 : ? : 0; 0 r ? : ? : 0; 1 r 0 : ? : 1; ? n 0 : ? : -; * ? 0 : ? : -; ? ? n : ? : -; endtable
endprimitive
module cell_(output q, input d, input ck, input rn); wire i, r; not (r, rn); dff_p u(i, d, ck, r); buf (q, i); endmodule

module readers(input div, input other, input p, output reg group, output reg exact, output reg thread, output reg kept, output reg swept);
  integer n = 0;
  reg held;
  always @(posedge div) group <= p;                                                          // a group of clocked processes
  always @(posedge div or negedge div) begin n = n + 1; if (div) exact = p; end               // a process with an event list
  initial forever begin @(posedge div) thread = p; end                                       // a thread
  always @(div) if (div) kept = p;                                                           // a block that keeps its value, and that somebody watches
  always @(other) held = ~p;                                                                 // ... and one in the sweep: nobody waits for it
  always @(negedge div) swept <= held;
endmodule

module chain(input clk, input rst_n, input div, input other, input d, output a, output b, output c, output [4:0] ra, output [4:0] rb, output [4:0] rc);
  wire a0, b0, b1, b2, c0;
  cell_ ua(a0, d, clk, rst_n); buf (a, a0);
  cell_ ub(b0, d, clk, rst_n); buf #0.1 (b1, b0); cell_ uc(b2, b1, clk, rst_n); buf (b, b2);
  cell_ ud(c0, d, clk, rst_n); buf #0.1 (c, c0);
  readers xa(div, other, a, ra[4], ra[3], ra[2], ra[1], ra[0]);
  readers xb(div, other, b, rb[4], rb[3], rb[2], rb[1], rb[0]);
  readers xc(div, other, c, rc[4], rc[3], rc[2], rc[1], rc[0]);
endmodule

module digital_udp_readers;
  reg clk = 0, rst_n = 1, div, other; reg [6:0] s = 7'h5b; wire a, b, c; wire [4:0] ra, rb, rc; integer i, good = 0, seen = 0; integer bad [4:0];
  chain u(clk, rst_n, div, other, s[0], a, b, c, ra, rb, rc);
  always @(posedge clk or negedge rst_n) if (!rst_n) div <= 0; else div <= ~div;
  always @(posedge clk or negedge rst_n) if (!rst_n) other <= 0; else if (!div) other <= ~other;
  initial forever @(a or b or c) seen = seen + 1;     // somebody watches
  initial forever @(ra[1] or rb[1] or rc[1]) seen = seen + 1;
  // The model: what each chain gives just behind the edge, and what it gave before.
  reg d1, k_a, k_b, k_c;
  task check(input [4:0] got, input want);
    begin
      for (i = 0; i < 5; i = i + 1) if (got[i] === (i == 0 ? ~want : want)) good = good + 1; else bad[i] = bad[i] + 1;
    end
  endtask
  integer k;
  initial begin
    for (k = 0; k < 5; k = k + 1) bad[k] = 0;
    #2 rst_n = 0; d1 = 0; #20 rst_n = 1;
    for (k = 0; k < 120; k = k + 1) begin
      #3 s = {s[5:0], s[6] ^ s[5]};
      // The clock `div` rises with every second edge: a has the new value then, b what the first of its cells had, c not yet.
      #2 if (k % 2 == 0) begin k_a = s[0]; k_b = d1; k_c = d1; end
      clk = 1; d1 = s[0];
      #5 clk = 0;
      if (k > 3 && k % 2) begin check(ra, k_a); check(rb, k_b); check(rc, k_c); end
    end
    $display("%0d good; bad: group %0d, event list %0d, thread %0d, kept %0d, in the sweep %0d; %0d changes", good, bad[4], bad[3], bad[2], bad[1], bad[0], seen);
    $finish;
  end
endmodule
