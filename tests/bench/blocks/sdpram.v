// simple dual-port RAM: byte enables by a generate loop of always blocks, a registered read port on the other clock edge set, $readmemh
module sdp #(parameter AW = 9, NB = 8) (input clk, input [NB-1:0] we, input [AW-1:0] wa, input [NB*8-1:0] d, input re, input [AW-1:0] ra, output reg [NB*8-1:0] q);
  reg [NB*8-1:0] mem [0:(1<<AW)-1]; reg [NB*8-1:0] q0;
  integer j; initial begin for (j = 0; j < (1<<AW); j = j + 1) mem[j] = {NB*8{1'b0}}; q0 = 0; q = 0; end
  genvar i; generate for (i = 0; i < NB; i = i + 1) begin : byt always @(posedge clk) if (we[i]) mem[wa][i*8+7 : i*8] <= d[i*8+7 : i*8]; end endgenerate
  always @(posedge clk) begin if (re) q0 <= mem[ra]; q <= q0; end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [63:0] l; reg [31:0] sum; wire [63:0] a;
  sdp r (.clk(clk), .we(l[7:0]), .wa(l[16:8]), .d(l), .re(l[33]), .ra(l[28:20]), .q(a));
  always @(posedge clk) if (rst) begin l <= 64'h0123456789abcdef; sum <= 0; end else begin l <= {l[62:0], l[63]^l[62]^l[60]^l[59]}; sum <= {sum[30:0], sum[31]} ^ a[31:0] ^ a[63:32]; end
  assign q = sum;
endmodule
