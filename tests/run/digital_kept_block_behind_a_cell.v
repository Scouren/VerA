//@ args: --run
// A block that keeps its value until what it names changes, and reads a register that it does not name, behind a net that events drive (a flip-flop that is
// a primitive, a wired net with strengths): each change of the net runs it once, and it finds the register as it was before the edge.
`timescale 1ns/1ns
primitive dff_p(q, d, c); output q; reg q; input d, c;
  table 0 r : ? : 0; 1 r : ? : 1; ? n : ? : -; * ? : ? : -; endtable
endprimitive
module digital_kept_block_behind_a_cell;
  reg clk = 0, was, r_was; reg [6:0] s = 7'h5b; reg r, h, k, m = 1'bx; wire p; integer i, good = 0, bad = 0;
  dff_p u(p, s[0], clk);
  always @(posedge clk) r <= s[1];
  always @(p) h = r;
  always @(p) if (p) k = ~r;
  reg mk = 1'bx;
  initial begin
    #1;
    for (i = 0; i < 200; i = i + 1) begin
      #4 was = p; r_was = r; clk = 1; #5 clk = 0;
      if (p !== was) begin m = r_was; if (p) mk = ~r_was; end
      if (h === m && k === mk) good = good + 1; else begin bad = bad + 1; if (bad < 4) $display("%0t: %b %b, not %b %b", $time, h, k, m, mk); end
      #1 s = {s[5:0], s[6] ^ s[5]};
    end
    $display("%0d good %0d bad", good, bad);
    $finish;
  end
endmodule
