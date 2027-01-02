//@ args: --run
// A latch that a cell without a delay (a primitive) closes, and whose data a register gives that is written with `<=` at the same edge: the cell gives its
// output before any `<=`, so the latch is closed when the new data come, and keeps the old ones, whatever kind of latch it is. Where the edge opens it, it takes
// the new ones. (The other way round: digital_udp_latch_closes.v.)
`timescale 1ns/1ps
primitive dff_p(q, d, c, r); output q; reg q; input d, c, r;
  table ? ? 1 : ? : 0; 0 r ? : ? : 0; 1 r 0 : ? : 1; ? n 0 : ? : -; * ? 0 : ? : -; ? ? n : ? : -; endtable
endprimitive
primitive lat_p(q, d, hold, r); output q; reg q; input d, hold, r;
  table ? ? 0 : ? : 0; 0 0 ? : ? : 0; 1 0 1 : ? : 1; * 1 1 : ? : -; ? 1 1 : ? : -; endtable
endprimitive
module cell_(output q, input d, input ck, input rn); wire i, r; not (r, rn); dff_p u(i, d, ck, r); buf (q, i); endmodule

module latches(input hold, input p, input rn, output [5:0] l);
  reg block; always @* if (!hold) block = p; assign l = {6{block}};
endmodule

module digital_udp_cell_closes_latch;
  reg clk = 0, rn = 1, d; reg [6:0] s = 7'h5b; wire c; wire [5:0] l; integer i, good = 0, bad = 0; reg was_c, was_d, m;
  cell_ u(c, s[0], clk, rn);
  always @(posedge clk or negedge rn) if (!rn) d <= 0; else d <= s[3] ^ s[5];
  latches a(c, d, rn, l);
  initial $monitor("m %0t %b %b %b", $time, c, d, l);
  initial begin
    #2 rn = 0; #20 rn = 1; m = 0;
    for (i = 0; i < 200; i = i + 1) begin
      #3 s = {s[5:0], s[6] ^ s[5]};
      #2 was_c = c; was_d = d; clk = 1;
      #5 if (!c) m = d; else if (!was_c) m = was_d;
      if (l === {6{m}}) good = good + 1;
      else begin bad = bad + 1; if (bad < 4) $display("%0t: %b not %b", $time, l, m); end
      clk = 0;
    end
    $display("%0d good %0d bad", good, bad);
    $finish;
  end
endmodule
