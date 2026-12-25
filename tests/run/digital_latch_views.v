//@ args: --run
// A block drives what the kernel reads and what only a thread reads, in a design with a latch.
module cell_t(input clk, input rst, input [63:0] s, output [31:0] q);
  reg [0:0] c13 [0:3]; reg [7:0] c14; reg [31:0] v23; integer i;
  always @* begin
    for (i = 0; i < 4; i = i + 1) c13[i] = 1'h1;
    c14 = 8'hff;
    if (s[17 +: 3] == 3) begin end
  end
  always @(posedge clk or posedge rst) if (rst) begin if (s[3:0] !== 9) $display("%0t %h", $time, c14); end
  always @(posedge clk) if (rst) v23 = c14 + s;
  reg [3:0] l; always @* if (s[0]) l = 5;
  assign q = {c13[0], c13[1], c13[2], c13[3]};
endmodule
module top;
  reg clk, rst; reg [63:0] s; wire [31:0] q;
  cell_t c(clk, rst, s ^ s, q);
  always @(posedge clk) if (rst) s <= 64'hf0e4ab77c62f7157; else s <= {s[62:0], s[63] ^ s[62]};
  initial begin
    clk = 0; rst = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0; #1 $display("%0t %h", $time, q);
  end
endmodule
