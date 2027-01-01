// AXI4-Lite slave with byte strobes in the usual generated style, and a small master
module axil_slave #(parameter DW = 32, AW = 6) (
  input aclk, input aresetn, input [AW-1:0] awaddr, input awvalid, output reg awready, input [DW-1:0] wdata, input [DW/8-1:0] wstrb, input wvalid, output reg wready,
  output reg [1:0] bresp, output reg bvalid, input bready, input [AW-1:0] araddr, input arvalid, output reg arready, output reg [DW-1:0] rdata, output reg [1:0] rresp, output reg rvalid, input rready);
  reg [DW-1:0] slv_reg [0:15]; reg [AW-1:0] axi_awaddr, axi_araddr; reg aw_en; reg [DW-1:0] reg_data_out; integer byte_index, i;
  wire wren = wready && wvalid && awready && awvalid; wire rden = arready & arvalid & ~rvalid;
  always @(posedge aclk) if (aresetn == 1'b0) begin awready <= 0; aw_en <= 1; end
    else if (~awready && awvalid && wvalid && aw_en) begin awready <= 1; aw_en <= 0; end
    else if (bready && bvalid) begin aw_en <= 1; awready <= 0; end else awready <= 0;
  always @(posedge aclk) if (aresetn == 1'b0) axi_awaddr <= 0; else if (~awready && awvalid && wvalid && aw_en) axi_awaddr <= awaddr;
  always @(posedge aclk) if (aresetn == 1'b0) wready <= 0; else wready <= ~wready && wvalid && awvalid && aw_en;
  always @(posedge aclk) if (aresetn == 1'b0) for (i = 0; i < 16; i = i + 1) slv_reg[i] <= 0;
    else if (wren) for (byte_index = 0; byte_index <= (DW/8)-1; byte_index = byte_index + 1) if (wstrb[byte_index] == 1) slv_reg[axi_awaddr[AW-1:2]][(byte_index*8) +: 8] <= wdata[(byte_index*8) +: 8];
  always @(posedge aclk) if (aresetn == 1'b0) begin bvalid <= 0; bresp <= 0; end
    else if (awready && awvalid && ~bvalid && wready && wvalid) begin bvalid <= 1; bresp <= 0; end else if (bready && bvalid) bvalid <= 0;
  always @(posedge aclk) if (aresetn == 1'b0) begin arready <= 0; axi_araddr <= 0; end else if (~arready && arvalid) begin arready <= 1; axi_araddr <= araddr; end else arready <= 0;
  always @(posedge aclk) if (aresetn == 1'b0) begin rvalid <= 0; rresp <= 0; end else if (arready && arvalid && ~rvalid) begin rvalid <= 1; rresp <= 0; end else if (rvalid && rready) rvalid <= 0;
  always @(*) case (axi_araddr[AW-1:2])
      4'h0: reg_data_out <= slv_reg[0]; 4'h1: reg_data_out <= slv_reg[1]; 4'h2: reg_data_out <= slv_reg[2]; 4'h3: reg_data_out <= slv_reg[3];
      4'hf: reg_data_out <= 32'hcafe0001; default: reg_data_out <= slv_reg[axi_araddr[AW-1:2]]; endcase
  always @(posedge aclk) if (aresetn == 1'b0) rdata <= 0; else if (rden) rdata <= reg_data_out;
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] l, sum; reg aw, w, ar; wire awr, wr, arr, bv, rv; wire [31:0] rd; wire [1:0] br, rr; wire rst_n = ~rst;
  axil_slave s (.aclk(clk), .aresetn(rst_n), .awaddr(l[7:2]), .awvalid(aw), .awready(awr), .wdata(l), .wstrb(l[11:8]), .wvalid(w), .wready(wr), .bresp(br), .bvalid(bv), .bready(1'b1),
    .araddr(l[17:12]), .arvalid(ar), .arready(arr), .rdata(rd), .rresp(rr), .rvalid(rv), .rready(1'b1));
  always @(posedge clk) if (!rst_n) begin l <= 32'h1; aw <= 0; w <= 0; ar <= 0; sum <= 0; end
    else begin if (!aw && !w) begin aw <= 1; w <= 1; l <= l * 32'd1103515245 + 32'd12345; end else begin if (awr) aw <= 0; if (wr) w <= 0; end
      if (!ar) ar <= 1; else if (arr) ar <= 0; if (rv) sum <= {sum[30:0], sum[31]} ^ rd; end
  assign q = sum;
endmodule
