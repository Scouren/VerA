// a ripple counter and a tap clock: events on one bit of a vector
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [7:0] c; genvar i; reg [15:0] tick; reg [31:0] s;
  always @(posedge clk or posedge rst) if (rst) c[0] <= 0; else c[0] <= ~c[0];
  generate for (i = 1; i < 8; i = i + 1) begin : r always @(negedge c[i-1] or posedge rst) if (rst) c[i] <= 0; else c[i] <= ~c[i]; end endgenerate
  always @(posedge c[2] or posedge rst) if (rst) tick <= 0; else tick <= tick + 1;
  always @(negedge clk) if (rst) s <= 0; else s <= s * 3 + {8'd0, tick, c};
  reg [31:0] o; always @(posedge clk) o <= s; assign q = o;
endmodule
