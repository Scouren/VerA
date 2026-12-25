// true dual-port RAM with byte enables: two blocks that write one memory, as in every FPGA template
module tdpram #(parameter AW = 10, NB = 4) (input clka, input ena, input [NB-1:0] wea, input [AW-1:0] addra, input [NB*8-1:0] dia, output reg [NB*8-1:0] doa,
  input clkb, input enb, input [NB-1:0] web, input [AW-1:0] addrb, input [NB*8-1:0] dib, output reg [NB*8-1:0] dob);
  reg [NB*8-1:0] ram [(1<<AW)-1:0]; integer i, ia, ib;
  initial begin for (i = 0; i < (1<<AW); i = i + 1) ram[i] = i; doa = 0; dob = 0; end
  always @(posedge clka) if (ena) begin for (ia = 0; ia < NB; ia = ia + 1) if (wea[ia]) ram[addra][ia*8 +: 8] <= dia[ia*8 +: 8]; doa <= ram[addra]; end
  always @(posedge clkb) if (enb) begin for (ib = 0; ib < NB; ib = ib + 1) if (web[ib]) ram[addrb][ib*8 +: 8] <= dib[ib*8 +: 8]; dob <= ram[addrb]; end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [63:0] l; reg [31:0] sum; wire [31:0] a, b;
  tdpram r (.clka(clk), .ena(1'b1), .wea(l[3:0]), .addra({l[12:4], 1'b0}), .dia(l[31:0]), .doa(a), .clkb(clk), .enb(l[60]), .web(l[43:40]), .addrb({l[52:44], 1'b1}), .dib(l[63:32]), .dob(b));
  always @(posedge clk) if (rst) begin l <= 64'h0123456789abcdef; sum <= 0; end else begin l <= {l[62:0], l[63]^l[62]^l[60]^l[59]}; sum <= {sum[30:0], sum[31]} ^ a ^ (b << 3); end
  assign q = sum;
endmodule
