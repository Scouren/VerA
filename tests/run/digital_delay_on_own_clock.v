//@ args: --run
// Registers with `<= #d` on clocks that the design makes itself, divided and gated ones, and a bench that looks before the delay is over, when it is, and
// behind it: the value is there d behind the edge and not before. So is it for another edge that comes in between.
`timescale 1ns/1ns
module design_(input clk, input en, input [3:0] d, output reg div, output reg [3:0] a, output reg [3:0] b, output reg [3:0] c);
  reg hold;
  initial begin div = 0; a = 0; b = 0; c = 0; end
  always @(posedge clk) div <= ~div;
  always @(posedge div) a <= #2 d;                 // on a divided clock
  always @(clk or en) if (!clk) hold = en;
  wire gate = clk & hold;
  always @(posedge gate) b <= #2 d;                // on a gated one
  always @(negedge div) c <= #2 a;
endmodule
module digital_delay_on_own_clock;
  reg clk = 0, en = 1; reg [3:0] d = 5, ma = 0, mb = 0, mc = 0, seen = 0, ms = 0; wire div; wire [3:0] a, b, c; integer i, k, good = 0, bad = 0; reg [3:0] na, nb, nc;
  design_ u(clk, en, d, div, a, b, c);
  reg between = 0; always @(posedge between) seen <= a;             // an edge of the bench's within the delay
  initial begin
    for (i = 0; i < 100; i = i + 1) begin
      #4 d = d * 5 + 3; en = i % 3 != 1;
      #1 na = div ? ma : d; nb = en ? d : mb; nc = div ? ma : mc; clk = 1;
      for (k = 0; k < 5; k = k + 1) begin
        #1;
        if (k == 0) begin between = 1; ms = ma; end
        if (k == 2) begin ma = na; mb = nb; mc = nc; end           // (at 2 itself it may be either)
        if (k != 1) if (a === ma && b === mb && c === mc && (k == 0 || seen === ms)) good = good + 1; else begin bad = bad + 1; if (bad < 4) $display("%0t, %0d behind: %0d %0d %0d %0d, not %0d %0d %0d %0d", $time, k + 1, a, b, c, seen, ma, mb, mc, ms); end
      end
      clk = 0; between = 0;
    end
    $display("%0d good %0d bad", good, bad);
    $finish;
  end
endmodule
