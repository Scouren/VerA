//@ args: --run
// IEEE 1364-2005 15.3.6: the offsets of $nochange, of which a negative one shrinks the window. The window of a clock
// that is high from 10 to 20 is (10 - start offset, 20 + end offset), ends excluded; each checker sees one data event.
`timescale 1ns / 1ns
module checker_ #(parameter at = 0, from = 0, to = 0) (input clk);
  reg d = 0, hit = 0;
  initial #at d = 1;
  specify
    $nochange(posedge clk, d, from, to, hit);
  endspecify
endmodule
module top;
  reg clk = 0;
  initial begin
    #10 clk = 1;
    #10 clk = 0;
  end
  checker_ #(9) a0(clk);   // before the level
  checker_ #(11) a1(clk);  // inside
  checker_ #(21) a2(clk);  // after
  checker_ #(8) b0(clk);   // (7, 23)
  checker_ #(6) b1(clk);
  checker_ #(22) b2(clk);
  checker_ #(24) b3(clk);
  checker_ #(12) c0(clk);  // (13, 18)
  checker_ #(14) c1(clk);
  checker_ #(17) c2(clk);
  checker_ #(19) c3(clk);
  checker_ #(11) e0(clk);  // (12, 22)
  checker_ #(13) e1(clk);
  checker_ #(21) e2(clk);
  checker_ #(8) f0(clk);  // (7, 17)
  checker_ #(18) f1(clk);
  defparam b0.from = 3, b0.to = 3, b1.from = 3, b1.to = 3, b2.from = 3, b2.to = 3, b3.from = 3, b3.to = 3;
  defparam c0.from = -3, c0.to = -2, c1.from = -3, c1.to = -2, c2.from = -3, c2.to = -2, c3.from = -3, c3.to = -2;
  defparam e0.from = -2, e0.to = 2, e1.from = -2, e1.to = 2, e2.from = -2, e2.to = 2;
  defparam f0.from = 3, f0.to = -3, f1.from = 3, f1.to = -3;
  initial #40 begin
    $display("none       %b%b%b (010)", a0.hit, a1.hit, a2.hit);
    $display("extended   %b%b%b%b (1010)", b0.hit, b1.hit, b2.hit, b3.hit);
    $display("shrunk     %b%b%b%b (0110)", c0.hit, c1.hit, c2.hit, c3.hit);
    $display("later      %b%b%b (011)", e0.hit, e1.hit, e2.hit);
    $display("earlier    %b%b (10)", f0.hit, f1.hit);
  end
endmodule
