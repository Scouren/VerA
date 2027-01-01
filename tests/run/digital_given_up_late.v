//@ args: --run
// The kernel is given up when most of it is made: a net that only the test bench reads divides 150 bits.
module top;
  reg clk = 0, div = 0; reg [15:0] s = 1; reg [149:0] r = 1; reg [40:0] t = 7; reg [30:0] m [0:3];
  wire [7:0] w = (r % s[1]) | r[9:2] ^ t[7:0];
  always @(posedge clk) begin div <= ~div; s <= s * 5 + 3; m[s[1:0]] <= t[33:3]; end
  always @(posedge div) begin r <= {r[100:0], r[149:101]} ^ s; t <= t * 3 + m[s[3:2]]; end
  integer i;
  initial begin
    for (i = 0; i < 4; i = i + 1) m[i] = i;
    for (i = 0; i < 40; i = i + 1) begin
      #5 clk = 1;
      #5 clk = 0;
      if (i % 8 == 7) $display("%0d %h %h %h %h", i, s, r, t, w);
    end
    $finish;
  end
endmodule
