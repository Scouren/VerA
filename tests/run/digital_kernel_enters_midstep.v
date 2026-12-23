//@ args: --run
// A gated and a divided clock: the design may enter its kernel only when no update is still due in
// the time step (tools/digital_fuzz.py --kind benches, seed 30).
module dut(input clk, input rst, input en, input [31:0] a, input [7:0] b, output [31:0] q, output reg [7:0] p, output z);
  reg [31:0] s, u; reg [3:0] c; reg [7:0] m [0:15]; reg k; integer i;
  wire g = clk & en;
  initial for (i = 0; i < 16; i = i + 1) m[i] = i * 7;
  reg d; initial d = 0; always @(posedge clk) d <= ~d;
  always @(posedge g or posedge rst) if (rst) begin s <= 104101418; c <= 0; k <= 0; end
    else begin c <= c + 1; if (1) s <= s + u + 1; k <= ~k; end
  always @(posedge d) if (rst) begin u <= 5; p <= 0; end else begin u <= u + s;
    if (c[1]) m[c] <= s[7:0]; p <= m[b[3:0]]; end
  assign q = s + {28'd0, c};
  assign z = k ^ en;
endmodule
module top;
  reg clk, clk2, rst, en, flag; reg [31:0] a, sum; reg [7:0] b; reg [15:0] t; integer n, seed, i, j;
  wire [31:0] q; wire [7:0] p; wire z;
  dut u(.clk(clk), .rst(rst), .en(en), .a(a), .b(b), .q(q), .p(p), .z(z));
  initial begin #1; forever #5 clk <= ~clk; end
  initial begin clk = 0; clk2 = 0; rst = 1; en = 1; a = 0; b = 0; sum = 0; n = 0; t = 0; flag = 0; seed = 614; repeat (4) @(negedge clk); #1 rst = 0;
    repeat (156) begin @(posedge clk);  a = (({b, b} + {en, en}) >> 3); b = (z ? (n && 8'd167) : (sum < sum)); a = (({z, z} * {t, t}) - ({flag, flag} ^ q)); n = n + 1; end
    #6 $display("end %0t %h %h %h %b", $time, sum, q, p, t); $finish; end
  always @(clk) begin en <= ((en & flag) | (n ? 1'd1 : t));  end
  always @(flag or negedge clk) begin b <= ((n & {flag, flag}) + (8'd85 + flag)); b <= ((p | {z, z}) - (p << 4)); end
  always @(posedge clk) begin a <= ((32'd26190 + {z, z}) - (p ? p : {b, b})); b <= (1'd0 ? (q & q) : (rst ^ p)); end
  initial #9860 begin $display("end %0t %h %h %h %b", $time, sum, q, p, t); $finish; end
endmodule
