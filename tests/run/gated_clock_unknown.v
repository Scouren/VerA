//@ args: --run
// A clock behind a gate whose enable is never set: its edges go from 0 to x and back. Beside it a divided clock, one more that comes late,
// and a reset that ends between two edges. A register on the falling edge of `div` has nothing to do while `div` rises, whatever the
// kernel leaves and enters in between.
module gated_clock_unknown;
  reg c0, c1, rst, enable;
  reg [1:0] seed = 2;
  reg div, r32, r40;
  reg [7:0] r21;
  wire gck = c0 & enable;
  always @(posedge c0 or posedge rst) if (rst) div <= 0; else div <= ~div;
  always @(negedge c1 or posedge rst) if (rst) r21 <= r32 + 1;
  always @(posedge gck) if (rst) r32 <= 1;
  always @(negedge div) if (rst) r40 <= seed; else r40 <= ~r40;
  initial begin #10 c0 = 0; forever #10 c0 = ~c0; end
  initial begin #10 c1 = 0; forever #20 c1 = ~c1; end
  initial begin
    #5 rst = 1;
    #9 $display("%0t %b %b %b", $time, r21, r32, r40);
    #10 $display("%0t %b %b %b", $time, r21, r32, r40);
    #9 rst = 0;
    repeat (8) #18 $display("%0t %b %b %b %b", $time, div, r21, r32, r40);
    $finish(0);
  end
endmodule
