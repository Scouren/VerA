//@ args: --run
// A part of a net that reaches past its end, beside a three-state gate on another bit (IEEE 1364-2005 5.2.1: what is outside is nothing).
module top;
  wire [7 : 0] high, low;
  reg a, en;
  reg [3 : 0] x;
  bufif1(high[2], a, en), (low[5], a, en);
  assign high[9 : 6] = x;
  assign low[1 : -2] = x;
  initial begin
    a = 1;
    en = 0;
    x = 4'b0110;
    #1 $display("%b %b", high, low);
    en = 1;
    #1 $display("%b %b", high, low);
    x = 4'b1001;
    a = 0;
    #1 $display("%b %b", high, low);
    $finish;
  end
endmodule
