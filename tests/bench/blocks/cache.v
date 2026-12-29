// two-way set-associative write-back cache: tag memories, LRU, a refill state machine, a slow main memory behind it
module cache #(parameter AW = 16, parameter IDX = 6, parameter OFF = 2) (
  input clk, input rst,
  input             cpu_req, input cpu_we, input [3:0] cpu_be, input [AW-1:0] cpu_addr, input [31:0] cpu_wdata,
  output reg        cpu_ack, output reg [31:0] cpu_rdata,
  output reg        mem_req, output reg mem_we, output reg [AW-1:0] mem_addr, output [31:0] mem_wdata,
  input             mem_ack, input [31:0] mem_rdata,
  output reg [15:0] hits, output reg [15:0] misses);
  localparam TAG = AW - IDX - OFF;
  localparam IDLE = 3'd0, LOOKUP = 3'd1, EVICT = 3'd2, REFILL = 3'd3, REPLAY = 3'd4, CLEAR = 3'd5;

  reg [TAG-1:0] tag0 [0:(1<<IDX)-1], tag1 [0:(1<<IDX)-1];
  reg [31:0]    data0 [0:(1<<(IDX+OFF))-1], data1 [0:(1<<(IDX+OFF))-1];
  reg [(1<<IDX)-1:0] valid0, valid1, dirty0, dirty1, lru;
  reg [2:0] state;
  reg       way;
  reg [OFF-1:0] beat;
  reg [AW-1:0] a;  reg we;  reg [3:0] be;  reg [31:0] wd;
  reg [TAG-1:0] t0, t1;  reg [31:0] d0, d1;

  wire [IDX-1:0] idx = a[OFF +: IDX];
  wire [OFF-1:0] off = a[0 +: OFF];
  wire [TAG-1:0] tag = a[AW-1 -: TAG];
  wire hit0 = valid0[idx] && t0 == tag;
  wire hit1 = valid1[idx] && t1 == tag;
  wire hit  = hit0 | hit1;
  wire victim = lru[idx];
  wire victim_dirty = victim ? (valid1[idx] & dirty1[idx]) : (valid0[idx] & dirty0[idx]);
  wire [31:0] line = hit1 ? d1 : d0;

  function [31:0] merge(input [31:0] old, input [31:0] neu, input [3:0] en);
    integer i;
    for (i = 0; i < 4; i = i + 1) merge[8*i +: 8] = en[i] ? neu[8*i +: 8] : old[8*i +: 8];
  endfunction

  assign mem_wdata = way ? data1[{idx, beat}] : data0[{idx, beat}];

  always @(posedge clk) begin
    if (rst) begin
      state <= IDLE; valid0 <= 0; valid1 <= 0; dirty0 <= 0; dirty1 <= 0; lru <= 0;
      cpu_ack <= 0; mem_req <= 0; mem_we <= 0; beat <= 0; hits <= 0; misses <= 0; way <= 0;
      a <= 0; we <= 0; be <= 0; wd <= 0; cpu_rdata <= 0; mem_addr <= 0;
    end else begin
      cpu_ack <= 1'b0;
      case (state)
        IDLE: if (cpu_req && !cpu_ack) begin
          a <= cpu_addr; we <= cpu_we; be <= cpu_be; wd <= cpu_wdata;
          t0 <= tag0[cpu_addr[OFF +: IDX]]; t1 <= tag1[cpu_addr[OFF +: IDX]];
          d0 <= data0[cpu_addr[0 +: IDX+OFF]]; d1 <= data1[cpu_addr[0 +: IDX+OFF]];
          state <= LOOKUP;
        end
        LOOKUP: if (hit) begin
          hits <= hits + 1;
          lru[idx] <= hit0;
          if (we) begin
            if (hit1) begin data1[{idx, off}] <= merge(d1, wd, be); dirty1[idx] <= 1'b1; end
            else      begin data0[{idx, off}] <= merge(d0, wd, be); dirty0[idx] <= 1'b1; end
          end
          cpu_rdata <= line; cpu_ack <= 1'b1; state <= IDLE;
        end else begin
          misses <= misses + 1;
          way <= victim; beat <= 0; mem_req <= 1'b1;
          if (victim_dirty) begin
            mem_we <= 1'b1; mem_addr <= {victim ? t1 : t0, idx, {OFF{1'b0}}}; state <= EVICT;
          end else begin
            mem_we <= 1'b0; mem_addr <= {tag, idx, {OFF{1'b0}}}; state <= REFILL;
          end
        end
        EVICT: if (mem_ack) begin
          beat <= beat + 1'b1; mem_addr[OFF-1:0] <= beat + 1'b1;
          if (&beat) begin mem_we <= 1'b0; mem_addr <= {tag, idx, {OFF{1'b0}}}; state <= REFILL; end
        end
        REFILL: if (mem_ack) begin
          if (way) data1[{idx, beat}] <= mem_rdata; else data0[{idx, beat}] <= mem_rdata;
          beat <= beat + 1'b1; mem_addr[OFF-1:0] <= beat + 1'b1;
          if (&beat) begin
            mem_req <= 1'b0;
            if (way) begin tag1[idx] <= tag; valid1[idx] <= 1'b1; dirty1[idx] <= 1'b0; end
            else     begin tag0[idx] <= tag; valid0[idx] <= 1'b1; dirty0[idx] <= 1'b0; end
            state <= REPLAY;
          end
        end
        REPLAY: begin
          t0 <= tag0[idx]; t1 <= tag1[idx]; d0 <= data0[{idx, off}]; d1 <= data1[{idx, off}];
          state <= LOOKUP;
        end
        default: state <= IDLE;
      endcase
    end
  end
endmodule

module main_memory #(parameter AW = 16, parameter LATENCY = 3) (
  input clk, input rst, input req, input we, input [AW-1:0] addr, input [31:0] wdata, output reg ack, output reg [31:0] rdata);
  reg [31:0] mem [0:(1<<AW)-1];
  reg [2:0] wait_cnt;
  integer i;
  initial for (i = 0; i < (1 << AW); i = i + 1) mem[i] = i * 32'h9E3779B1;
  always @(posedge clk)
    if (rst) begin ack <= 1'b0; wait_cnt <= 0; rdata <= 0; end
    else begin
      ack <= 1'b0;
      if (req && !ack) begin
        if (wait_cnt == LATENCY) begin
          wait_cnt <= 0; ack <= 1'b1;
          if (we) mem[addr] <= wdata; else rdata <= mem[addr];
        end else wait_cnt <= wait_cnt + 1'b1;
      end
    end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] lfsr, sum;  reg req;  reg [15:0] walk;
  wire ack;  wire [31:0] rd, mw, mr;  wire mq, mwe, mk;  wire [15:0] ma, hits, misses;
  // mostly local accesses, now and then a jump
  wire [15:0] addr = lfsr[3:0] == 0 ? lfsr[31:16] : walk + lfsr[9:4];
  cache u_cache (.clk(clk), .rst(rst), .cpu_req(req), .cpu_we(lfsr[12]), .cpu_be(lfsr[16:13]), .cpu_addr(addr), .cpu_wdata(sum),
                 .cpu_ack(ack), .cpu_rdata(rd), .mem_req(mq), .mem_we(mwe), .mem_addr(ma), .mem_wdata(mw), .mem_ack(mk), .mem_rdata(mr),
                 .hits(hits), .misses(misses));
  main_memory u_mem (.clk(clk), .rst(rst), .req(mq), .we(mwe), .addr(ma), .wdata(mw), .ack(mk), .rdata(mr));
  always @(posedge clk)
    if (rst) begin lfsr <= 32'h1234567; sum <= 0; req <= 1'b0; walk <= 0; end
    else begin
      req <= 1'b1;
      if (ack) begin
        lfsr <= {lfsr[30:0], lfsr[31] ^ lfsr[21] ^ lfsr[1] ^ lfsr[0]};
        sum <= {sum[30:0], sum[31]} ^ rd;
        if (lfsr[3:0] == 0) walk <= addr;
      end
    end
  assign q = sum ^ {hits, misses};
endmodule
