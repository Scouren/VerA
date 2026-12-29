//@ args: --run
// Logic that keeps its value may be the last that has an x: u0 (its list does not name `s`) and the latch u1 take one at time 0, when every register
// is still x, and nothing wakes them again. Registers read them late.
module dut(input clk, input rst, input [7:0] cfg, output [7:0] q, output [7:0] q1);
  reg [7:0] s, a, k0, k1, cnt;
  always @(posedge clk) if (rst) begin s <= 1; cnt <= 0; a <= 3; k0 <= 0; k1 <= 0; end
    else begin s <= {s, s[7] ^ s[5]}; cnt <= cnt + 1; a <= a + s; if (cnt == 200) begin k0 <= u0; k1 <= u1; end end
  reg [7:0] u0, u1;
  always @(cfg) u0 = cfg + s;
  wire open = cnt == 8'hF0;
  always @* if (open) u1 = a;
  assign q = a ^ k0, q1 = a ^ k1;
endmodule
module top;
  reg clk, rst; reg [7:0] cfg; wire [7:0] q, q1; integer i;
  dut u(clk, rst, cfg, q, q1);
  initial begin
    clk = 0; rst = 1; cfg = 3;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0;
    for (i = 0; i < 199; i = i + 1) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %b %b", $time, q, q1);
    for (i = 0; i < 9; i = i + 1) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %b %b", $time, q, q1);
    for (i = 0; i < 99; i = i + 1) begin #5 clk = 1; #5 clk = 0; end
    #1 $display("%0t %b %b", $time, q, q1);
    $finish;
  end
endmodule
