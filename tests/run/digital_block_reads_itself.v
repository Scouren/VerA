//@ args: --run
// A block that reads variables of its own on the way to its value, looked at by $display alone: evaluated once, from beginning to end
// (functions 9356). And seventy clocks that the design gates itself, with a latch each: more than a mask of groups has bits.
module block(input clk, input rst, output [7:0] q);
  function [7:0] f; input [71:0] a; f = 1'h1 & a[34]; endfunction
  function automatic g; input [71:0] a; input [31:0] b; g = f(1'h1); endfunction
  reg [39:0] r; reg [15:0] other; reg [7:0] t, u; reg [71:0] c; wire s; assign s = r;
  always @* begin t = 8'hf3; case (s) 2'd1: begin t = 8'he5; u = 8'h7d; end default: u = 8'h65; endcase end
  always @* begin c = 1'h1; c = t[c[2:0]] | g(u, t[0]); end
  always @(posedge clk) if (rst) r <= 40'h3cf0d93335; else r <= r + 1;
  always @(posedge clk) if (rst) other <= 0; else other <= other + 3;
  assign q = c ^ other;
endmodule
module gated #(parameter ME = 0) (input clk, input rst, input en, input [7:0] d, output reg [7:0] n);
  reg open; wire mine = clk & open;
  always @* if (!clk) open = en | rst;
  always @(posedge mine) if (rst) n <= ME; else n <= {n[6:0], n[7]} + d;
endmodule
module top;
  reg clk, rst; wire [7:0] q; integer i, k; reg [69:0] en; wire [7:0] n [0:69]; reg [15:0] sum;
  block b(.clk(clk), .rst(rst), .q(q));
  genvar g;
  generate for (g = 0; g < 70; g = g + 1) begin : u gated #(g) c(.clk(clk), .rst(rst), .en(en[g]), .d(n[(g + 9) % 70]), .n(n[g])); end endgenerate
  always @(posedge clk) if (rst) en <= 70'h2f_1234567890abcde; else en <= {en[68:0], en[69] ^ en[63]};
  initial begin
    clk = 0; rst = 1; repeat (3) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < 120; i = i + 1) begin
      #5 clk = 1; #5 clk = 0;
      if (i % 11 == 3) begin sum = 0; for (k = 0; k < 70; k = k + 1) sum = {sum[14:0], sum[15]} ^ n[k]; $display("%0d %h %h", i, q, sum); end
    end
    $finish;
  end
endmodule
