// combinational logic with a hand-written sensitivity list that forgets a signal which only changes together with the listed ones
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] a, b, y, s; reg [1:0] op;
  always @(a or op) case (op) 0: y = a + b; 1: y = a - b; 2: y = a ^ b; default: y = a & b; endcase
  always @(posedge clk) if (rst) begin a <= 1; b <= 7; op <= 0; s <= 0; end else begin a <= a * 32'd1664525 + 32'd1013904223; b <= {b[30:0], b[31] ^ b[21]}; op <= op + 1; s <= {s[30:0], s[31]} ^ y; end
  assign q = s;
endmodule
