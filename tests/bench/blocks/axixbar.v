// AXI4-Lite style crossbar: three masters, four slaves, address decode, round-robin arbiters per slave, registered responses, packed ports
module rr_arb #(parameter N = 3) (input clk, input rst, input [N-1:0] req, input take, output reg [N-1:0] gnt);
  reg [N-1:0] last;
  integer i, j;  reg hit;
  always @(*) begin
    gnt = {N{1'b0}};
    hit = 1'b0;
    for (i = 0; i < N; i = i + 1)          // from the one after `last`
      for (j = 0; j < N; j = j + 1)
        if (!hit && last[j] && req[(j + i + 1) % N]) begin gnt[(j + i + 1) % N] = 1'b1; hit = 1'b1; end
  end
  always @(posedge clk) if (rst) last <= {{N-1{1'b0}}, 1'b1}; else if (take && |gnt) last <= gnt;
endmodule

module axi_xbar #(parameter M = 3, parameter S = 4, parameter AW = 32, parameter DW = 32) (
  input clk, input rst,
  input  [M-1:0] m_valid, input [M-1:0] m_write, input [M*AW-1:0] m_addr, input [M*DW-1:0] m_wdata, input [M*DW/8-1:0] m_strb,
  output [M-1:0] m_ready, output reg [M-1:0] m_rvalid, output reg [M*DW-1:0] m_rdata, output reg [M*2-1:0] m_resp,
  output reg [S-1:0] s_valid, output reg [S-1:0] s_write, output reg [S*AW-1:0] s_addr, output reg [S*DW-1:0] s_wdata, output reg [S*DW/8-1:0] s_strb,
  input  [S-1:0] s_ready, input [S*DW-1:0] s_rdata);
  wire [M*S-1:0] req, gnt;       // [slave][master]
  reg  [M*S-1:0] owner;          // who waits for the answer of the slave
  wire [S-1:0] idle = ~s_valid | s_ready;
  wire [M-1:0] miss;
  genvar m, s;
  generate
    for (s = 0; s < S; s = s + 1) begin : g_slave
      for (m = 0; m < M; m = m + 1) begin : g_req
        assign req[s*M + m] = m_valid[m] && m_addr[m*AW + 28 +: 4] == s;
      end
      rr_arb #(.N(M)) u_arb (.clk(clk), .rst(rst), .req(req[s*M +: M]), .take(idle[s]), .gnt(gnt[s*M +: M]));
    end
    for (m = 0; m < M; m = m + 1) begin : g_master
      wire [S-1:0] take;
      for (s = 0; s < S; s = s + 1) begin : g_take
        assign take[s] = gnt[s*M + m] & idle[s];
      end
      assign miss[m] = m_valid[m] && m_addr[m*AW + 28 +: 4] >= S;
      assign m_ready[m] = |take | miss[m];
    end
  endgenerate
  integer i, k;
  always @(posedge clk)
    if (rst) begin s_valid <= 0; s_write <= 0; s_addr <= 0; s_wdata <= 0; s_strb <= 0; owner <= 0; end
    else
      for (i = 0; i < S; i = i + 1)
        if (idle[i]) begin
          s_valid[i] <= |gnt[i*M +: M];
          owner[i*M +: M] <= gnt[i*M +: M];
          for (k = 0; k < M; k = k + 1)
            if (gnt[i*M + k]) begin
              s_write[i] <= m_write[k];
              s_addr[i*AW +: AW] <= m_addr[k*AW +: AW];
              s_wdata[i*DW +: DW] <= m_wdata[k*DW +: DW];
              s_strb[i*DW/8 +: DW/8] <= m_strb[k*DW/8 +: DW/8];
            end
        end
  integer p, r;
  always @(posedge clk)
    if (rst) begin m_rvalid <= 0; m_rdata <= 0; m_resp <= 0; end
    else
      for (p = 0; p < M; p = p + 1) begin
        m_rvalid[p] <= miss[p];
        m_resp[p*2 +: 2] <= miss[p] ? 2'b11 : 2'b00;
        for (r = 0; r < S; r = r + 1)
          if (s_valid[r] && s_ready[r] && owner[r*M + p]) begin
            m_rvalid[p] <= 1'b1;
            m_rdata[p*DW +: DW] <= s_rdata[r*DW +: DW];
          end
      end
endmodule

module axi_ram #(parameter LOG = 8, parameter SLOW = 0) (
  input clk, input rst, input valid, input write, input [31:0] addr, input [31:0] wdata, input [3:0] strb, output ready, output [31:0] rdata);
  reg [31:0] mem [0:(1<<LOG)-1];  reg [1:0] c;  integer i;
  initial for (i = 0; i < (1 << LOG); i = i + 1) mem[i] = i * 32'h01000193;
  wire [LOG-1:0] a = addr[LOG+1:2];
  assign ready = c == SLOW;
  assign rdata = mem[a];
  always @(posedge clk) begin
    if (rst || (valid && ready)) c <= 0; else if (valid) c <= c + 1;
    if (valid && ready && write)
      for (i = 0; i < 4; i = i + 1) if (strb[i]) mem[a][8*i +: 8] <= wdata[8*i +: 8];
  end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  localparam M = 3, S = 4;
  wire [M-1:0] v, w, rdy, rv;  wire [M*32-1:0] ad, wd, rd;  wire [M*4-1:0] sb;  wire [M*2-1:0] rs;
  wire [S-1:0] sv, sw, sr;  wire [S*32-1:0] sa, sd, srd;  wire [S*4-1:0] ss;
  wire [31:0] sum [0:M-1];
  axi_xbar #(.M(M), .S(S)) u_x (clk, rst, v, w, ad, wd, sb, rdy, rv, rd, rs, sv, sw, sa, sd, ss, sr, srd);
  genvar g;
  generate
    for (g = 0; g < M; g = g + 1) begin : mst
      reg [31:0] l, s;  reg valid;
      assign v[g] = valid, w[g] = l[5], sb[4*g +: 4] = l[9:6], ad[32*g +: 32] = {l[30:28] > 4 ? 4'd1 : {1'b0, l[30:28]}, 18'd0, l[19:10]}, wd[32*g +: 32] = l ^ s;
      assign sum[g] = s;
      always @(posedge clk)
        if (rst) begin l <= 32'h1000_0001 * (g + 1) + 32'h55; s <= 0; valid <= 1'b0; end
        else begin
          if (!valid || rdy[g]) begin l <= l * 32'd1664525 + 32'd1013904223; valid <= l[27:26] != 0; end
          if (rv[g]) s <= {s[30:0], s[31]} ^ rd[32*g +: 32] ^ rs[2*g +: 2];
        end
    end
    for (g = 0; g < S; g = g + 1) begin : slv
      axi_ram #(.LOG(8), .SLOW(g)) u (clk, rst, sv[g], sw[g], sa[32*g +: 32], sd[32*g +: 32], ss[4*g +: 4], sr[g], srd[32*g +: 32]);
    end
  endgenerate
  assign q = sum[0] ^ sum[1] ^ sum[2];
endmodule
