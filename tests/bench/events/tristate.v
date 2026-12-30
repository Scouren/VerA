// A bus of 32 bits with 16 tristate drivers of different strengths, pull-ups, and a wired-and net.
`ifndef N
`define N 100
`endif
module talker(input [31:0] d, input en, inout [31:0] bus);
  bufif1 (strong0, weak1) #(2, 3, 4) b [31:0] (bus, d, en);
endmodule
module tristate;
  reg [31:0] d; reg [15:0] en; tri [31:0] bus; wand [31:0] w; integer n; reg [31:0] sum; genvar g;
  pullup (pull1) p [31:0] (bus);
  generate for (g = 0; g < 16; g = g + 1) begin : t
    talker u(d ^ {8{g[3:0]}}, en[g], bus);
    assign #1 w = en[g] ? d >> g : 32'hffffffff;
  end endgenerate
  initial begin
    d = 1; en = 1; sum = 0;
    for (n = 0; n < `N; n = n + 1) begin
      #20 sum = {sum[30:0], sum[31]} ^ bus ^ w;
      d = {d[30:0], d[31] ^ d[21] ^ d[1] ^ d[0]};
      en = {en[14:0], en[15]};
    end
    $display("%h", sum);
  end
endmodule
