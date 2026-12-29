//@ args: --run
// `always @(cfg) c4 = s;` runs once, at time 0, when s is x: c4 stays x (IEEE 1364-2005 9.7.2). The steps by which a compiled program brings a net
// up to date when somebody reads it ran the block anew, with the s of then: q looked known.
module zr2 #(parameter W = 8, X = 0) (input clk, input [7:0] a, output reg [15:0] y);
  always @(posedge clk) y <= {{X{1'b0}}, a};
endmodule
module dut(input clk, input rst, input ck2, input [63:0] s, input [7:0] cfg, output [31:0] q);
  reg [15:0] r1;
  wire [15:0] z3;
  reg [7:0] c4;
  reg [15:0] c5;
  reg [39:0] m6 [0:7]; integer im6; initial for (im6 = 0; im6 < 8; im6 = im6 + 1) m6[im6] = im6 * 3;
  reg [39:0] r7;
  zr2 #(.W(10), .X(0)) uz3(clk, 8'd0 | r1[10:3], z3);
  always @(cfg) c4 = s;
  always @* begin c5 = ((cfg[7:4] & r1[10]) ^ (z3[9:2] | cfg)); if (s[6]) c5 = c5 + z3[4:1]; end
  always @(negedge clk) m6[s[53:51]][23:16] <= s;
  always @(posedge clk) m6[0] <= r1;
  always @(posedge clk) r7 <= m6[cfg[2:0]];
  assign q = (c4) ^ (r7);
endmodule
module top;
  reg clk, rst; reg [63:0] s; reg [7:0] cfg; reg [31:0] sum; wire [31:0] q; integer i;
  reg ck2; dut u(clk, rst, ck2, s, cfg, q);
  always @(posedge clk) if (rst) s <= 64'hb65bab7e7b513dfb; else s <= {s[62:0], s[63] ^ s[62] ^ s[60] ^ s[59]};
  initial begin
    clk = 0; rst = 1; cfg = 3; sum = 0;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0; #1 $display("%0t %h", $time, q);
    for (i = 0; i < 9; i = i + 1) begin #5 clk = 1; #5 clk = 0;  end
    #1 $display("%0t %h %h", $time, q, sum);
    if ($test$plusargs("bad")) force u.c5 = 0;
    for (i = 0; i < 80; i = i + 1) begin #3 clk = 1; #3 clk = 0;  end
    #1 $display("%0t %h %h", $time, q, sum);
  end
endmodule
