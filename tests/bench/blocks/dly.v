// "#1" in the other places engineers put it: continuous assignments and an output register of a memory
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] mem [0:63]; reg [31:0] l, s, d; wire [5:0] a; wire [31:0] m; integer i; initial for (i = 0; i < 64; i = i + 1) mem[i] = i;
  assign #1 a = l[5:0]; assign #1 m = mem[a];
  always @(posedge clk) if (rst) begin l <= 1; s <= 0; end else begin l <= l * 32'd1664525 + 32'd1013904223; s <= {s[30:0], s[31]} ^ m; if (l[9]) mem[l[15:10]] <= l; end
  assign q = s;
endmodule
