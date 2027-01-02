//@ args: --run
// A latch between a cell without a delay (a primitive) and a register that is written with `<=` in the same time step and closes it: the cell gives its
// output while the latch is still open. So the new output passes if the latch was open before the edge or is open after it, whatever kind of latch it is.
`timescale 1ns/1ps
primitive dff_p(q, d, c, r); output q; reg q; input d, c, r;
  table ? ? 1 : ? : 0; 0 r ? : ? : 0; 1 r 0 : ? : 1; ? n 0 : ? : -; * ? 0 : ? : -; ? ? n : ? : -; endtable
endprimitive
primitive lat_p(q, d, hold, r); output q; reg q; input d, hold, r;
  table ? ? 0 : ? : 0; 0 0 ? : ? : 0; 1 0 1 : ? : 1; * 1 1 : ? : -; ? 1 1 : ? : -; endtable
endprimitive
module cell_(output q, input d, input ck, input rn); wire i, r; not (r, rn); dff_p u(i, d, ck, r); buf (q, i); endmodule

module latches(input hold, input p, input rn, output [5:0] l);
  reg block, full, two; wire cell_latch, back, high, low, s, r;
  always @* if (!hold) block = p;
  always @(hold or p) case (hold) 1'b0: full = p; endcase
  reg t; always @* begin t = ~hold; if (t) two = p; end
  lat_p u(cell_latch, p, hold, rn);
  assign back = hold ? back : p;
  nand (s, p, ~hold), (r, ~p, ~hold), (high, s, low), (low, r, high);
  assign l = {block, full, two, cell_latch, back, high};
endmodule

module digital_udp_latch_closes;
  reg clk = 0, rn = 1, div, en; reg [6:0] s = 7'h5b; wire p; wire [5:0] by_div, by_en; integer i, good = 0, bad = 0; reg was_div, was_en, m_div, m_en;
  cell_ u(p, s[0], clk, rn);
  always @(posedge clk or negedge rn) if (!rn) div <= 0; else div <= ~div;
  always @(posedge clk or negedge rn) if (!rn) en <= 0; else en <= s[3] ^ s[5];
  latches a(div, p, rn, by_div);
  latches b(en, p, rn, by_en);
  initial begin
    #2 rn = 0; #20 rn = 1; m_div = 0; m_en = 0;
    for (i = 0; i < 200; i = i + 1) begin
      #3 s = {s[5:0], s[6] ^ s[5]};
      #2 was_div = div; was_en = en; clk = 1;
      #5 if (!was_div || !div) m_div = p;
      if (!was_en || !en) m_en = p;
      if (by_div === {6{m_div}} && by_en === {6{m_en}}) good = good + 1;
      else begin bad = bad + 1; if (bad < 4) $display("%0t: %b not %b, %b not %b", $time, by_div, m_div, by_en, m_en); end
      clk = 0;
    end
    $display("%0d good %0d bad", good, bad);
    $finish;
  end
endmodule
