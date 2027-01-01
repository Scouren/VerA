// clocked blocks written with =, as beginners' and much published code has them: a counter that others read, a divided clock made with =
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [25:0] count; reg slow; reg [31:0] a, b, sum; reg [7:0] leds;
  always @(posedge clk) begin if (rst) begin count = 0; slow = 0; end else begin count = count + 1; if (count[2:0] == 3'd0) slow = ~slow; end end
  always @(posedge slow or posedge rst) if (rst) leds <= 1; else leds <= {leds[6:0], leds[7] ^ leds[5] ^ leds[4] ^ leds[3]};
  always @(negedge clk) if (rst) begin a <= 0; b <= 1; end else begin a <= a + {24'd0, leds} + count; b <= {b[30:0], b[31]} ^ a; end
  reg [31:0] o; always @(posedge clk) o <= b; assign q = o;
endmodule
