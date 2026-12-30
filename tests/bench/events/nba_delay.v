// `q <= #1 d` in 512 registers that are looked at in between: the update of each is an event.
`ifndef N
`define N 100
`endif
module stage(input clk, input [15:0] d, output reg [15:0] q);
  initial q = 0;
  always @(posedge clk) q <= #1 d + 16'd3;
endmodule
module nba_delay;
  reg clk; reg [15:0] in; wire [15:0] w [0:512]; genvar g; reg [15:0] seen;
  assign w[0] = in;
  generate for (g = 0; g < 512; g = g + 1) begin : s stage u(clk, w[g], w[g + 1]); end endgenerate
  always @(w[256]) seen = seen ^ w[256];
  initial begin
    clk = 0; in = 1; seen = 0;
    repeat (`N) begin #5 clk = 1; in <= #2 {in[14:0], in[15] ^ in[4]}; #5 clk = 0; end
    $display("%h %h", w[512], seen);
  end
endmodule
