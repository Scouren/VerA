//@ args: --run --std=1364-2005 -Wtruncation
// The lint `truncation` (IEEE 1364-2005 5.6): an assignment that loses bits, once per source line whatever the number
// of instances. The lines marked `none` lose nothing: a carry, constants that fit, a wider target, a comparison, a select.
module sub(input [7:0] b, output [3:0] y);
  assign y = b;                    // 8 bits into 4
endmodule
module top;
  reg [3:0] a;
  reg [7:0] b;
  reg [2:0] c;
  reg signed [3:0] s;
  reg f;
  wire [3:0] y, z;
  sub u1(b, y);
  sub u2(b, z);
  initial begin
    b = 200;                       // none
    a = b;                         // 8 bits into 4
    c = 9;                         // 4 bits into 3
    c <= #1 a;                     // 4 bits into 3
    a = {b, 1'b0} >> 1;            // 9 bits into 4
    a = a + 1; b = a; a = 15;      // none
    s = -1; s = -8;                // none
    f = a == b; a = f ? 3 : 4;     // none
    a = b[3:0]; a = b[3:0] & 8;    // none
    #2 $display("%0d %0d %0d", y, z, c);
  end
endmodule
