// four-channel DMA engine: descriptors in registers, round-robin between channels, a small FIFO between read and write side, interrupts
module sync_fifo #(parameter W = 32, parameter LOG = 3) (
  input clk, input rst_n, input push, input [W-1:0] din, input pop, output [W-1:0] dout, output full, output empty, output reg [LOG:0] level);
  reg [W-1:0] mem [0:(1<<LOG)-1];
  reg [LOG-1:0] wp, rp;
  assign full = level[LOG];
  assign empty = level == 0;
  assign dout = mem[rp];
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin wp <= 0; rp <= 0; level <= 0; end
    else begin
      if (push && !full) begin mem[wp] <= din; wp <= wp + 1; end
      if (pop && !empty) rp <= rp + 1;
      case ({push && !full, pop && !empty})
        2'b10: level <= level + 1;
        2'b01: level <= level - 1;
        default: level <= level;
      endcase
    end
endmodule

module dma_channel #(parameter ID = 0) (
  input clk, input rst_n,
  input cfg_we, input [1:0] cfg_reg, input [31:0] cfg_wd,
  input grant, input step_rd, input step_wr,
  output want, output reg busy, output reg done,
  output reg [11:0] src, output reg [11:0] dst, output reg [7:0] rd_left, output reg [7:0] wr_left, output reg inc_src, output reg inc_dst);
  assign want = busy & (|wr_left);
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin
      busy <= 1'b0; done <= 1'b0; src <= 0; dst <= 0; rd_left <= 0; wr_left <= 0; inc_src <= 1; inc_dst <= 1;
    end else begin
      done <= 1'b0;
      if (cfg_we && !busy)
        case (cfg_reg)
          2'd0: src <= cfg_wd[11:0];
          2'd1: dst <= cfg_wd[11:0];
          2'd2: begin rd_left <= cfg_wd[7:0]; wr_left <= cfg_wd[7:0]; end
          2'd3: begin busy <= cfg_wd[0]; inc_src <= cfg_wd[1]; inc_dst <= cfg_wd[2]; end
        endcase
      if (busy && grant && step_rd) begin rd_left <= rd_left - 1; if (inc_src) src <= src + 1; end
      if (busy && grant && step_wr) begin
        wr_left <= wr_left - 1; if (inc_dst) dst <= dst + 1;
        if (wr_left == 1) begin busy <= 1'b0; done <= 1'b1; end
      end
    end
endmodule

module dma #(parameter N = 4) (
  input clk, input rst_n, input cfg_we, input [3:0] cfg_addr, input [31:0] cfg_wd,
  output mem_rd, output [11:0] mem_ra, input [31:0] mem_rdata, output mem_wr, output [11:0] mem_wa, output [31:0] mem_wdata,
  output reg [N-1:0] irq, input irq_clear, output [N-1:0] busy);
  wire [N-1:0] want, done;
  wire [12*N-1:0] src, dst;
  wire [8*N-1:0] rl, wl;
  reg [1:0] cur;  reg active;  reg [3:0] burst;
  reg rd_d;
  wire full, empty;  wire [3:0] level;
  genvar g;
  generate for (g = 0; g < N; g = g + 1) begin : ch
    dma_channel #(.ID(g)) u (.clk(clk), .rst_n(rst_n), .cfg_we(cfg_we && cfg_addr[3:2] == g), .cfg_reg(cfg_addr[1:0]), .cfg_wd(cfg_wd),
      .grant(active && cur == g), .step_rd(mem_rd), .step_wr(mem_wr), .want(want[g]), .busy(busy[g]), .done(done[g]),
      .src(src[12*g +: 12]), .dst(dst[12*g +: 12]), .rd_left(rl[8*g +: 8]), .wr_left(wl[8*g +: 8]), .inc_src(), .inc_dst());
  end endgenerate
  assign mem_ra = src[12*cur +: 12];
  assign mem_wa = dst[12*cur +: 12];
  assign mem_rd = active && rl[8*cur +: 8] != 0 && level < 6 && burst != 0;
  assign mem_wr = active && !empty;
  sync_fifo #(32, 3) u_fifo (.clk(clk), .rst_n(rst_n), .push(rd_d), .din(mem_rdata), .pop(mem_wr), .dout(mem_wdata), .full(full), .empty(empty), .level(level));

  // round robin: the next channel that wants the bus, once the data in flight has gone
  reg [1:0] nxt;  reg found;  integer i;
  always @* begin
    nxt = cur; found = 1'b0;
    for (i = 1; i <= N; i = i + 1)
      if (!found && want[(cur + i) % N]) begin nxt = (cur + i) % N; found = 1'b1; end
  end
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin cur <= 0; active <= 0; burst <= 0; rd_d <= 0; irq <= 0; end
    else begin
      rd_d <= mem_rd;
      irq <= (irq_clear ? {N{1'b0}} : irq) | done;
      if (!active) begin
        if (found) begin cur <= nxt; active <= 1'b1; burst <= 4'd8; end
      end else begin
        if (mem_rd) burst <= burst - 1;
        if (!mem_rd && !rd_d && empty) active <= 1'b0;
      end
    end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] mem [0:4095];  reg [31:0] rdata, sum, lfsr;  reg [5:0] seq;
  wire rd, wr;  wire [11:0] ra, wa;  wire [31:0] wd;  wire [3:0] irq, busy;
  reg cfg_we;  reg [3:0] cfg_addr;  reg [31:0] cfg_wd;  reg clr;
  integer i;
  initial for (i = 0; i < 4096; i = i + 1) mem[i] = {i[15:0], ~i[15:0]};
  dma u_dma (.clk(clk), .rst_n(~rst), .cfg_we(cfg_we), .cfg_addr(cfg_addr), .cfg_wd(cfg_wd), .mem_rd(rd), .mem_ra(ra), .mem_rdata(rdata),
             .mem_wr(wr), .mem_wa(wa), .mem_wdata(wd), .irq(irq), .irq_clear(clr), .busy(busy));
  always @(posedge clk) begin
    if (rd) rdata <= mem[ra];
    if (wr) mem[wa] <= wd ^ {wd[15:0], wd[31:16]};
  end
  // a processor that programs one free channel after the other
  always @(posedge clk)
    if (rst) begin seq <= 0; cfg_we <= 0; cfg_addr <= 0; cfg_wd <= 0; clr <= 0; lfsr <= 32'hACE1_0001; sum <= 0; end
    else begin
      cfg_we <= 1'b0; clr <= 1'b0;
      if (|irq) begin clr <= 1'b1; sum <= {sum[26:0], sum[31:27]} + {irq, wa, busy}; end
      if (wr) sum <= sum ^ wd;
      seq <= seq + 1;
      if (seq[1:0] == 0 && !busy[seq[5:4]]) begin
        cfg_we <= 1'b1; cfg_addr <= {seq[5:4], seq[3:2]};
        lfsr <= lfsr[0] ? (lfsr >> 1) ^ 32'hEDB88320 : lfsr >> 1;
        case (seq[3:2])
          2'd2: cfg_wd <= {27'd0, lfsr[4:0]} + 1;
          2'd3: cfg_wd <= {29'd0, lfsr[5:4] != 0, 1'b1, 1'b1};
          default: cfg_wd <= lfsr;
        endcase
      end
    end
  assign q = sum ^ {irq, busy, wa, ra};
endmodule
