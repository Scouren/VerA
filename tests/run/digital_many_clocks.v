//@ args: --run --std=1364-2005
// Eighty clocks out of latches and gates, more than one word of processes, and what they do at every kind of edge: up,
// down, from and to x and z. They lie side by side in a compiled program, which looks at them all at once.
module gate(input clk, input en, input [1:0] how, input [7:0] d, output reg [7:0] up, output reg [7:0] down);
  reg open; wire gated, odd;
  always @* if (!clk) open = en;
  assign gated = clk & open;
  assign odd = how == 0 ? gated : how == 1 ? 1'bx : how == 2 ? 1'bz : ~gated;
  initial begin up = 0; down = 0; end
  always @(posedge gated) up <= up * 3 + d;
  always @(negedge odd) down <= down * 5 + 1;
endmodule

module top;
  reg clk; reg [79:0] en; reg [159:0] how; reg [31:0] r; integer k, i;
  wire [7:0] up [0:79], down [0:79]; reg [31:0] sum_up, sum_down;
  genvar g;
  generate for (g = 0; g < 80; g = g + 1) begin : c
    gate u(clk, en[g], how[2 * g +: 2], r[7:0] ^ g, up[g], down[g]);
  end endgenerate
  initial begin
    clk = 0; en = 0; how = 0; r = 1;
    for (k = 0; k < 200; k = k + 1) begin
      #5 clk = 1;
      #1 r = {r[30:0], r[31] ^ r[21] ^ r[1] ^ r[0]}; en = {en[47:0], r};
      if (k % 10 == 9) how = {how[127:0], r & {32{k > 100}}};
      if (k % 50 == 49) clk = k == 99 ? 1'bx : 1'bz;
      #4 clk = 0;
      #1 if (k % 20 == 19) begin
        sum_up = 0; sum_down = 0;
        for (i = 0; i < 80; i = i + 1) begin sum_up = sum_up * 31 + up[i]; sum_down = sum_down * 31 + down[i]; end
        $display("%0d %h %h %h %h", k, sum_up, sum_down, up[79], down[0]);
      end
    end
  end
endmodule
