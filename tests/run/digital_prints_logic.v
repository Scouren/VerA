//@ args: --run
// Two processes of a kernel print logic of more than 64 bits and what is made of it: the first evaluates it, and what
// that has found stays when the process's own writes are undone.
module cell_t(input clk, input rst, input [63:0] s);
  reg [15:0] r1 [1:2]; reg [63:0] r3; reg [31:0] r4; reg [63:0] r7; reg [15:0] r6;
  reg [99:0] c12; reg [15:0] c19;
  always @* begin
    c12 = 100'h1;
    c12[(r3[6:0] % 100)] = s[r4[5:0]];
  end
  always @* begin
    c19 = (c12 + 4'h1);
  end
  always @(posedge clk) if (rst) r3 <= 64'h57b6feaf5e02ecb0;
  else $display("%0t %h", $time, (r3[c12[5:0]] ? (c12 ? r7 : s) : 32'hdb3e2756));
  always @(posedge clk) if (!rst) begin
      if (r7[0]) $display("%0t %o", $time, c19);
      r4 <= 32'hffffffff;
  end
  always @(posedge clk) if (rst) r7 <= 64'h62227d36197a4c5f;
endmodule
module top;
  reg clk, rst; reg [63:0] s; integer i;
  cell_t c(clk, rst, s);
  always @(posedge clk) if (rst) s <= 64'h8520474a3fce4d53; else s <= {s[62:0], s[63] ^ s[62]};
  initial begin
    clk = 0; rst = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0; #1;
    for (i = 0; i < 6; i = i + 1) begin #5 clk = 1; #5 clk = 0; end
  end
endmodule
