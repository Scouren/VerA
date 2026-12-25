//@ args: --run
// One literal in instances whose contexts have different widths (IEEE 1364-2005 3.5.1, 5.4.1, 5.5.3): each instance extends
// it for itself. An unsized x fills the width, a signed literal extends with its sign, an unsigned one with 0.
// The literal with more digits than its size is one place in the source: one warning, not one per instance.
module m;
  parameter W = 8;
  reg [W-1:0] x, ones, neg, pos;
  reg [3:0] cut;
  integer k;
  initial begin
    #W x = 'bx;
    ones = -1;
    neg = 4'sb1010;
    pos = 4'b1010;
    cut = 4'h1F;
    k = 0;
    if (12'hABC > neg) k = k + 1;      // unsigned, 12 bits or W
    if (4'sb1010 < 0) k = k + 2;       // signed: -6 < 0
    $display("W=%0d %b %h %h %h %h k=%0d", W, x, ones, neg, pos, cut, k);
  end
endmodule
module top;
  m #(.W(4)) b();
  m #(.W(5)) c();
  m a();
  m #(.W(20)) d();
  m #(.W(68)) e();
endmodule
