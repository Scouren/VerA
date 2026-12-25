//@ args: --run --std=1364-2005
// What a clock made with `=` wakes runs in the active events of the edge, and its `<=` lands with the others of that edge; what a clock
// divided with `<=` wakes comes after those (11.3): p takes the new c where both clocks come from one edge of clk (the sixth line).
module twice;                                  // what a clock made with `=` wakes comes before what one made with `<=` does, at one edge
  reg clk = 0, fast = 0, half = 0, rst = 1;
  reg [7:0] c, p;
  reg [1:0] n = 0;
  wire g = ~fast;
  always #5 clk = ~clk;
  always @(posedge clk) begin n = n + 1; if (n != 0) fast = ~fast; end
  always @(posedge clk) half <= ~half;
  always @(posedge g) if (rst) c <= 0; else c <= c + 1;
  always @(negedge half) if (rst) p <= 0; else p <= c;
  initial begin #42 rst = 0; repeat (8) #10 $display("twice %h %h %b", c, p, fast); #4000 $display("twice %h %h", c, p); $finish; end
endmodule
