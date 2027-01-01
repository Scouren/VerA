//@ args: --run
// The design leaves its kernel within a time step, by a bench that writes its enable at the edge: no
// edge of the gated clock may be lost or seen twice (tools/digital_fuzz.py --kind benches, seed 111).
module dut(input clk, input rst, input en, input [31:0] a, input [7:0] b, output [31:0] q, output reg [7:0] p, output z);
  reg [31:0] s, u; reg [3:0] c; reg [7:0] m [0:15]; reg k; integer i;
  wire g = clk & en;
  initial for (i = 0; i < 16; i = i + 1) m[i] = i * 7;
  always @(posedge g) if (rst) begin s <= 1352338007; c <= 0; k <= 0; end
    else begin c <= c + 1; if (b[0]) s <= s + u + 1; k <= ~k; end
  always @(posedge clk) if (rst) begin u <= 5; p <= 0; end else begin u <= u ^ (s >> 3);
    if (c[1]) m[c] <= p + 1; p <= s[15:8]; end
  assign q = {s[15:0], p, b};
  assign z = c == b[3:0];
endmodule
module top;
  reg clk = 0, clk2, rst, en, flag; reg [31:0] a, sum; reg [7:0] b; reg [15:0] t; integer n, seed, i, j;
  wire [31:0] q; wire [7:0] p; wire z;
  dut u(.clk(clk), .rst(rst), .en(en), .a(a), .b(b), .q(q), .p(p), .z(z));
  always #5 clk = ~clk;
  initial begin clk = 0; clk2 = 0; rst = 1; en = 1; a = 0; b = 0; sum = 0; n = 0; t = 0; flag = 0; seed = 925; repeat (2) @(negedge clk); #1 rst = 0;
    repeat (143) begin @(posedge clk);  b = (p ? (q | a) : (q == flag)); a = ((q * a) | {en, en}); n = n + 1; n = n + 1; end
    #3 $display("end %0t %h %h %h %b", $time, sum, q, p, t); $finish; end
  always @(posedge clk) begin en = ($random(seed) >> 3) ^ b; a = ((32'd34107 + {t, t}) | (en - flag)); end
  always @(negedge clk) begin a <= ((sum | {t, t}) * ({z, z} | {b, b}));  end
  always @(negedge clk) begin a <= ((q == {rst, rst}) ^ ({z, z} & 32'd38014)); en <= ((rst << 3) < (1'd1 * 1'd0)); end
  initial #9080 begin $display("end %0t %h %h %h %b", $time, sum, q, p, t); $finish; end
endmodule
