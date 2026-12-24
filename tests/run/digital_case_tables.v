//@ args: --run
// `case` with many constant items: dense, sparse, with a default that is no constant and without one (the variable keeps its value),
// `casez` and `casex` with items that overlap (the first one counts, 9.5), items that no value matches, unknown selectors.
module dec(input clk, input [15:0] a, output reg [7:0] d, output reg [7:0] e, output reg [7:0] f, output reg [7:0] g, output reg [7:0] h);
  reg [7:0] keep;
  always @* case (a[3:0]) 0: d = 8'h11; 1: d = 8'h22; 2: d = 8'h33; 3: d = 8'h44; 5: d = 8'h55; 6: d = 8'h66; 9: d = 8'h99; 9: d = 8'h00; 12: d = 8'hcc; 15: d = 8'hff; default: d = 8'h77; endcase
  always @* case (a) 16'h0003: e = 1; 16'h0010: e = 2; 16'h0123: e = 3; 16'h0200: e = 4; 16'h0333: e = 5; 16'h0456: e = 6; 16'h0777: e = 7; 16'h0fff: e = 8; 16'h0a0a: e = 9; default: e = a[15:8] ^ a[7:0]; endcase
  always @* casez (a[7:0]) 8'b1???_???1: f = 1; 8'b?1??_??1?: f = 2; 8'b??1?_?1??: f = 3; 8'b0000_00x0: f = 4; 8'b???1_1???: f = 5; 8'b0000_0000: f = 6; 8'b0???_0???: f = 7; 8'b1010_1010: f = 8; 8'b1???_????: f = 9; default: f = 10; endcase
  always @* casex (a[6:0]) 7'b1xx_0000: g = 1; 7'bx1x_0001: g = 2; 7'bxx1_0010: g = 3; 7'b000_xxxx: g = 4; 7'b111_1zz1: g = 5; 7'b101_x0x0: g = a[7:0]; 7'b010_1111: g = 7; 7'b011_1???: g = 8; default: g = 0; endcase
  always @(posedge clk) begin
    case (a[4:0]) 0: keep = 1; 1: keep = 2; 2: keep = 4; 3: keep = 8; 7: keep = 16; 8: keep = 32; 9: keep = 64; 20: keep = 128; 21: keep = 255; endcase
    h <= keep;
  end
endmodule
module top;
  reg clk; reg [15:0] a, s; wire [7:0] d, e, f, g, h; reg [31:0] sum; integer k;
  dec u(clk, a, d, e, f, g, h);
  always @(posedge clk) begin s <= s * 16'd25173 + 16'd13849; a <= k % 3 == 0 ? s & 16'h0fff : k % 3 == 1 ? s >> 8 : s; if (k == 200) a <= 16'h01x3; if (k == 201) a <= 16'bzzzz_0000_1zz0_x011; end
  initial begin
    clk = 0; s = 16'h1357; a = 0; sum = 0;
    for (k = 0; k < 600; k = k + 1) begin
      #5 clk = 1; #5 clk = 0; #1;
      if (k == 201 || k == 202) $display("%b: %h %h %h %h %h", a, d, e, f, g, h); else sum = {sum[30:0], sum[31]} ^ {d, e, f, g} ^ h;
      if (k % 100 == 99) $display("%0t %h %h %h %h %h %h", $time, sum, d, e, f, g, h);
      if (k == 203) sum = k;
    end
    $finish;
  end
endmodule
