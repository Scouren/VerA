//@ args: --run
// `release` of a select ends the force on those bits only (IEEE 1364-2005 9.3.2).
module digital_release_select;
  wire [3:0] w;
  wire [7:0] v;
  wire [7:0] u;
  reg [7:0] a;
  assign w = 4'b0000;
  assign v = 8'h00;
  assign u = 8'hff;
  initial begin
    force w = 4'b1111;
    #1 release w[3:2];
    #1 $display("the upper two released: %b", w);           // 0011
    release w[0];
    #1 $display("and the lowest: %b", w);                   // 0010
    release w;
    #1 $display("all: %b", w);                              // 0000

    a = 8'ha5;
    force v = a;
    #1 release v[4:3];                                      // both sides stay, and follow `a`
    #1 $display("a hole in the middle: %b", v);             // 10100101 -> 101_00_101
    a = 8'hff;
    #1 $display("the rest follows: %b", v);                 // 11100111
    a = 8'h00; release v[7];                                // released in the step of a change
    #1 $display("in the step of a change: %b", v);          // 00000000
    a = 8'hff;
    #1 $display("and after it: %b", v);                     // 01100111
    release v[6:0];
    #1 $display("none left: %b", v);                        // 00000000

    force u = 8'h00;
    force u[5:2] = 4'b1010;                                 // a later force on part of them
    #1 $display("two forces: %b", u);                       // 00101000
    release u[3:0];
    #1 $display("both end there: %b", u);                   // 00101111
    force {u[7:6], w} = 6'b01_0110;
    #1 release u[7];
    #1 $display("a part of a concatenation: %b %b", u, w);  // 11101111 0110
  end
endmodule
