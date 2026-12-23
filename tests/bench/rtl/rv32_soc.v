// A small computer: a five-stage RV32I pipeline (forwarding, load-use interlock, branches
// resolved in EX, a two-bit branch predictor), direct-mapped instruction and data caches in front
// of one memory with wait states, a UART with a transmit FIFO, a timer with an interrupt flag that
// software polls, and a word that software folds its results into. The program (tools/digital_rtl.py
// assembles it from tests/bench/rtl/rv32_soc.s and writes it over the line PROGRAM below) computes
// a CRC, sorts and multiplies matrices for ever.
module rv32_regfile(input clk, input [4:0] ra1, input [4:0] ra2, output [31:0] rd1, output [31:0] rd2,
                    input we, input [4:0] wa, input [31:0] wd);
  reg [31:0] x [0:31];
  integer i;
  initial for (i = 0; i < 32; i = i + 1) x[i] = 32'd0;
  always @(posedge clk) if (we && wa != 5'd0) x[wa] <= wd;
  // What is being written is what is read.
  assign rd1 = ra1 == 5'd0 ? 32'd0 : we && wa == ra1 ? wd : x[ra1];
  assign rd2 = ra2 == 5'd0 ? 32'd0 : we && wa == ra2 ? wd : x[ra2];
endmodule

module rv32_alu(input [3:0] op, input [31:0] a, input [31:0] b, output reg [31:0] y);
  wire [4:0] sh = b[4:0];
  always @* begin
    case (op)
      4'd0: y = a + b;
      4'd1: y = a - b;
      4'd2: y = a << sh;
      4'd3: y = {31'd0, $signed(a) < $signed(b)};
      4'd4: y = {31'd0, a < b};
      4'd5: y = a ^ b;
      4'd6: y = a >> sh;
      4'd7: y = $signed(a) >>> sh;
      4'd8: y = a | b;
      4'd9: y = a & b;
      default: y = b;
    endcase
  end
endmodule

module rv32_decode(input [31:0] ir, output reg [31:0] imm, output reg [3:0] aluop, output reg use_pc, output reg use_imm,
                   output reg wen, output reg load, output reg store, output reg branch, output reg jal, output reg jalr,
                   output reg reads1, output reg reads2);
  wire [6:0] opc = ir[6:0];
  wire [2:0] f3 = ir[14:12];
  wire [31:0] imm_i = {{20{ir[31]}}, ir[31:20]};
  wire [31:0] imm_s = {{20{ir[31]}}, ir[31:25], ir[11:7]};
  wire [31:0] imm_b = {{19{ir[31]}}, ir[31], ir[7], ir[30:25], ir[11:8], 1'b0};
  wire [31:0] imm_u = {ir[31:12], 12'd0};
  wire [31:0] imm_j = {{11{ir[31]}}, ir[31], ir[19:12], ir[20], ir[30:21], 1'b0};
  always @* begin
    imm = imm_i;
    aluop = 4'd0;
    use_pc = 1'b0; use_imm = 1'b1; wen = 1'b0; load = 1'b0; store = 1'b0; branch = 1'b0; jal = 1'b0; jalr = 1'b0;
    reads1 = 1'b0; reads2 = 1'b0;
    case (opc)
      7'b0110111: begin imm = imm_u; aluop = 4'd10; wen = 1'b1; end
      7'b0010111: begin imm = imm_u; use_pc = 1'b1; wen = 1'b1; end
      7'b1101111: begin imm = imm_j; jal = 1'b1; wen = 1'b1; end
      7'b1100111: begin jalr = 1'b1; wen = 1'b1; reads1 = 1'b1; end
      7'b1100011: begin imm = imm_b; branch = 1'b1; use_imm = 1'b0; reads1 = 1'b1; reads2 = 1'b1; end
      7'b0000011: begin load = 1'b1; wen = 1'b1; reads1 = 1'b1; end
      7'b0100011: begin imm = imm_s; store = 1'b1; reads1 = 1'b1; reads2 = 1'b1; end
      7'b0010011, 7'b0110011: begin
        use_imm = ~opc[5]; wen = 1'b1; reads1 = 1'b1; reads2 = opc[5];
        case (f3)
          3'd0: aluop = opc[5] && ir[30] ? 4'd1 : 4'd0;
          3'd1: aluop = 4'd2;
          3'd2: aluop = 4'd3;
          3'd3: aluop = 4'd4;
          3'd4: aluop = 4'd5;
          3'd5: aluop = ir[30] ? 4'd7 : 4'd6;
          3'd6: aluop = 4'd8;
          default: aluop = 4'd9;
        endcase
      end
      default: ;
    endcase
  end
endmodule

// 64 lines of four words. A miss reads the line, one word at a time.
module rv32_icache(input clk, input rst, input [31:0] pc, input req, output hit, output [31:0] data,
                   output reg mreq, output [31:0] maddr, input mack, input [31:0] mdata);
  reg [31:0] words [0:255];
  reg [21:0] tags [0:63];
  reg [63:0] valid;
  reg [1:0] beat;
  reg [27:0] line;
  wire [5:0] index = pc[9:4];
  assign hit = valid[index] && tags[index] == pc[31:10];
  assign data = words[pc[9:2]];
  assign maddr = {line, beat, 2'b00};
  always @(posedge clk)
    if (rst) begin
      valid <= 64'd0;
      mreq <= 1'b0;
      beat <= 2'd0;
      line <= 28'd0;
    end else if (mreq) begin
      if (mack) begin
        words[{line[5:0], beat}] <= mdata;
        beat <= beat + 2'd1;
        if (beat == 2'd3) begin
          mreq <= 1'b0;
          valid[line[5:0]] <= 1'b1;
          tags[line[5:0]] <= line[27:6];
        end
      end
    end else if (req && !hit) begin
      mreq <= 1'b1;
      beat <= 2'd0;
      line <= pc[31:4];
      valid[index] <= 1'b0;
    end
endmodule

// 64 lines of four words, write-through, no allocation on a write.
module rv32_dcache(input clk, input rst, input [31:0] addr, input rd, input wr, input [3:0] be, input [31:0] wdata,
                   output [31:0] rdata, output ready,
                   output reg mreq, output reg mwe, output reg [3:0] mbe, output [31:0] maddr, output reg [31:0] mwdata, input mack, input [31:0] mdata);
  reg [31:0] words [0:255];
  reg [21:0] tags [0:63];
  reg [63:0] valid;
  reg [1:0] beat;
  reg [29:0] at;
  reg wrote;
  wire [5:0] index = addr[9:4];
  wire hit = valid[index] && tags[index] == addr[31:10];
  assign rdata = words[addr[9:2]];
  assign ready = rd ? hit && !mreq : wr ? wrote : 1'b1;
  assign maddr = {at[29:2], mwe ? at[1:0] : beat, 2'b00};
  wire [31:0] keep = {{8{~be[3]}}, {8{~be[2]}}, {8{~be[1]}}, {8{~be[0]}}};
  always @(posedge clk)
    if (rst) begin
      valid <= 64'd0;
      mreq <= 1'b0; mwe <= 1'b0; mbe <= 4'd0; mwdata <= 32'd0;
      beat <= 2'd0; at <= 30'd0; wrote <= 1'b0;
    end else begin
      wrote <= 1'b0;
      if (mreq) begin
        if (mack) begin
          if (mwe) begin
            mreq <= 1'b0; mwe <= 1'b0; wrote <= 1'b1;
          end else begin
            words[{at[7:2], beat}] <= mdata;
            beat <= beat + 2'd1;
            if (beat == 2'd3) begin
              mreq <= 1'b0;
              valid[at[7:2]] <= 1'b1;
              tags[at[7:2]] <= at[29:8];
            end
          end
        end
      end else if (wr && !wrote) begin
        mreq <= 1'b1; mwe <= 1'b1; mbe <= be; mwdata <= wdata; at <= addr[31:2];
        if (hit) words[addr[9:2]] <= (words[addr[9:2]] & keep) | (wdata & ~keep);
      end else if (rd && !hit) begin
        mreq <= 1'b1; mwe <= 1'b0; beat <= 2'd0; at <= addr[31:2];
        valid[index] <= 1'b0;
      end
    end
endmodule

// Two ports onto one memory of 4096 words; the data side goes first. A word takes two cycles.
module rv32_memory(input clk, input rst, input ireq, input [31:0] iaddr, output reg iack, output reg [31:0] idata,
                   input dreq, input dwe, input [3:0] dbe, input [31:0] daddr, input [31:0] dwdata, output reg dack, output reg [31:0] ddata);
  reg [31:0] mem [0:4095];
  integer i;
  initial begin
    for (i = 0; i < 4096; i = i + 1) mem[i] = 32'd0;
    //PROGRAM
  end
  wire [11:0] da = daddr[13:2], ia = iaddr[13:2];
  wire dgo = dreq && !dack, igo = ireq && !iack && !dgo;
  always @(posedge clk)
    if (rst) begin
      iack <= 1'b0; dack <= 1'b0; idata <= 32'd0; ddata <= 32'd0;
    end else begin
      dack <= dgo;
      iack <= igo;
      if (dgo) begin
        ddata <= mem[da];
        if (dwe) begin
          if (dbe[0]) mem[da][7:0] <= dwdata[7:0];
          if (dbe[1]) mem[da][15:8] <= dwdata[15:8];
          if (dbe[2]) mem[da][23:16] <= dwdata[23:16];
          if (dbe[3]) mem[da][31:24] <= dwdata[31:24];
        end
      end
      if (igo) idata <= mem[ia];
    end
endmodule

module rv32_uart(input clk, input rst, input wr, input [7:0] wdata, output full, output busy, output reg txd, output reg [15:0] sent);
  reg [7:0] fifo [0:15];
  reg [4:0] wp, rp;
  reg [3:0] divide;
  reg [3:0] bitn;
  reg [9:0] shift;
  wire empty = wp == rp;
  assign full = wp[3:0] == rp[3:0] && wp[4] != rp[4];
  assign busy = bitn != 4'd0;
  integer i;
  initial for (i = 0; i < 16; i = i + 1) fifo[i] = 8'd0;
  always @(posedge clk)
    if (rst) begin
      wp <= 5'd0; rp <= 5'd0; divide <= 4'd0; bitn <= 4'd0; shift <= 10'h3ff; txd <= 1'b1; sent <= 16'd0;
    end else begin
      if (wr && !full) begin
        fifo[wp[3:0]] <= wdata;
        wp <= wp + 5'd1;
      end
      divide <= divide + 4'd1;
      if (divide == 4'd15) begin
        if (busy) begin
          txd <= shift[0];
          shift <= {1'b1, shift[9:1]};
          bitn <= bitn - 4'd1;
          if (bitn == 4'd1) sent <= sent + 16'd1;
        end else if (!empty) begin
          shift <= {1'b1, fifo[rp[3:0]], 1'b0};
          bitn <= 4'd10;
          rp <= rp + 5'd1;
        end
      end
    end
endmodule

module rv32_timer(input clk, input rst, input wr, input [31:0] wdata, output reg [31:0] count, output reg irq);
  reg [31:0] compare;
  reg [7:0] prescale;
  always @(posedge clk)
    if (rst) begin
      count <= 32'd0; compare <= 32'd1000; prescale <= 8'd0; irq <= 1'b0;
    end else begin
      prescale <= prescale + 8'd1;
      if (wr) begin compare <= wdata; irq <= 1'b0; end
      if (prescale == 8'd255) begin
        count <= count + 32'd1;
        if (count == compare) irq <= 1'b1;
      end
    end
endmodule

module rv32_core(input clk, input rst,
                 output [31:0] pc_f, output fetch, input ihit, input [31:0] idata,
                 output [31:0] daddr, output drd, output dwr, output [3:0] dbe, output [31:0] dwdata, input [31:0] drdata, input dready,
                 output reg [31:0] retired);
  // fetch
  reg [31:0] pc;
  reg [1:0] bht [0:63];
  integer i;
  initial for (i = 0; i < 64; i = i + 1) bht[i] = 2'd1;
  // decode
  reg [31:0] d_ir, d_pc;
  reg d_valid, d_taken;
  // execute
  reg [31:0] x_pc, x_imm, x_a, x_b;
  reg [4:0] x_rs1, x_rs2, x_rd;
  reg [3:0] x_op;
  reg [2:0] x_f3;
  reg x_valid, x_usepc, x_useimm, x_wen, x_load, x_store, x_branch, x_jal, x_jalr, x_taken;
  // memory
  reg [31:0] m_y, m_sd;
  reg [4:0] m_rd;
  reg [2:0] m_f3;
  reg m_valid, m_wen, m_load, m_store;
  // write back
  reg [31:0] w_y;
  reg [4:0] w_rd;
  reg w_wen, w_valid;

  wire [31:0] d_imm, r1, r2;
  wire [3:0] d_op;
  wire d_usepc, d_useimm, d_wen, d_load, d_store, d_branch, d_jal, d_jalr, d_reads1, d_reads2;
  rv32_decode dec(.ir(d_ir), .imm(d_imm), .aluop(d_op), .use_pc(d_usepc), .use_imm(d_useimm), .wen(d_wen), .load(d_load), .store(d_store),
                  .branch(d_branch), .jal(d_jal), .jalr(d_jalr), .reads1(d_reads1), .reads2(d_reads2));
  rv32_regfile rf(.clk(clk), .ra1(d_ir[19:15]), .ra2(d_ir[24:20]), .rd1(r1), .rd2(r2), .we(w_wen && w_valid), .wa(w_rd), .wd(w_y));

  // execute
  reg [31:0] a, b;
  always @* begin
    a = x_a;
    b = x_b;
    if (w_valid && w_wen && w_rd == x_rs1 && x_rs1 != 5'd0) a = w_y;
    if (w_valid && w_wen && w_rd == x_rs2 && x_rs2 != 5'd0) b = w_y;
    if (m_valid && m_wen && !m_load && m_rd == x_rs1 && x_rs1 != 5'd0) a = m_y;
    if (m_valid && m_wen && !m_load && m_rd == x_rs2 && x_rs2 != 5'd0) b = m_y;
  end
  wire [31:0] y;
  rv32_alu alu(.op(x_op), .a(x_usepc ? x_pc : a), .b(x_useimm ? x_imm : b), .y(y));
  reg cond;
  always @*
    case (x_f3)
      3'd0: cond = a == b;
      3'd1: cond = a != b;
      3'd4: cond = $signed(a) < $signed(b);
      3'd5: cond = !($signed(a) < $signed(b));
      3'd6: cond = a < b;
      default: cond = !(a < b);
    endcase
  wire x_go = x_branch && cond || x_jal || x_jalr;
  wire [31:0] x_seq = x_pc + 32'd4;
  wire [31:0] x_target = x_jalr ? (a + x_imm) & 32'hfffffffe : x_pc + x_imm;
  wire [31:0] x_next = x_go ? x_target : x_seq;
  wire x_wrong = x_valid && x_go != x_taken || x_valid && x_jalr;

  // memory
  wire m_wait = m_valid && (m_load || m_store) && !dready;
  assign daddr = m_y;
  assign drd = m_valid && m_load;
  assign dwr = m_valid && m_store;
  assign dbe = m_f3[1:0] == 2'd0 ? 4'b0001 << m_y[1:0] : m_f3[1:0] == 2'd1 ? 4'b0011 << {m_y[1], 1'b0} : 4'b1111;
  assign dwdata = m_f3[1:0] == 2'd0 ? {4{m_sd[7:0]}} : m_f3[1:0] == 2'd1 ? {2{m_sd[15:0]}} : m_sd;
  wire [31:0] moved = drdata >> {m_y[1:0], 3'b000};
  reg [31:0] loaded;
  always @*
    case (m_f3)
      3'd0: loaded = {{24{moved[7]}}, moved[7:0]};
      3'd1: loaded = {{16{moved[15]}}, moved[15:0]};
      3'd4: loaded = {24'd0, moved[7:0]};
      3'd5: loaded = {16'd0, moved[15:0]};
      default: loaded = moved;
    endcase

  // decode
  wire use_after_load = x_valid && x_load && x_rd != 5'd0 && (d_reads1 && x_rd == d_ir[19:15] || d_reads2 && x_rd == d_ir[24:20]);
  wire d_stall = d_valid && use_after_load;
  // Predicted in decode: a jump, and a branch its counter says is taken.
  wire d_go = d_valid && !d_stall && (d_jal || d_branch && d_taken);
  wire [31:0] d_target = d_pc + d_imm;
  assign pc_f = pc;
  assign fetch = !m_wait;

  always @(posedge clk)
    if (rst) begin
      pc <= 32'd0; retired <= 32'd0;
      d_valid <= 1'b0; d_ir <= 32'h13; d_pc <= 32'd0; d_taken <= 1'b0;
      x_valid <= 1'b0; x_pc <= 32'd0; x_imm <= 32'd0; x_a <= 32'd0; x_b <= 32'd0; x_rs1 <= 5'd0; x_rs2 <= 5'd0; x_rd <= 5'd0;
      x_op <= 4'd0; x_f3 <= 3'd0; x_usepc <= 1'b0; x_useimm <= 1'b0; x_wen <= 1'b0; x_load <= 1'b0; x_store <= 1'b0; x_branch <= 1'b0;
      x_jal <= 1'b0; x_jalr <= 1'b0; x_taken <= 1'b0;
      m_valid <= 1'b0; m_y <= 32'd0; m_sd <= 32'd0; m_rd <= 5'd0; m_f3 <= 3'd0; m_wen <= 1'b0; m_load <= 1'b0; m_store <= 1'b0;
      w_valid <= 1'b0; w_wen <= 1'b0; w_rd <= 5'd0; w_y <= 32'd0;
    end else if (m_wait) begin
      w_valid <= 1'b0;
      // What write back held is lost to the bypass: keep it.
      if (w_valid && w_wen && w_rd == x_rs1 && x_rs1 != 5'd0) x_a <= w_y;
      if (w_valid && w_wen && w_rd == x_rs2 && x_rs2 != 5'd0) x_b <= w_y;
    end else begin
      // write back
      w_valid <= m_valid;
      w_wen <= m_wen;
      w_rd <= m_rd;
      w_y <= m_load ? loaded : m_y;
      if (m_valid) retired <= retired + 32'd1;
      // memory
      m_valid <= x_valid;
      m_y <= x_jal || x_jalr ? x_seq : y;
      m_sd <= b;
      m_rd <= x_rd;
      m_f3 <= x_f3;
      m_wen <= x_wen;
      m_load <= x_load;
      m_store <= x_store;
      if (x_valid && x_branch)
        bht[x_pc[7:2]] <= cond ? (bht[x_pc[7:2]] == 2'd3 ? 2'd3 : bht[x_pc[7:2]] + 2'd1)
                               : (bht[x_pc[7:2]] == 2'd0 ? 2'd0 : bht[x_pc[7:2]] - 2'd1);
      // execute
      if (d_stall || x_wrong) x_valid <= 1'b0;
      else begin
        x_valid <= d_valid;
        x_pc <= d_pc;
        x_imm <= d_imm;
        x_a <= r1;
        x_b <= r2;
        x_rs1 <= d_ir[19:15];
        x_rs2 <= d_ir[24:20];
        x_rd <= d_ir[11:7];
        x_op <= d_op;
        x_f3 <= d_ir[14:12];
        x_usepc <= d_usepc;
        x_useimm <= d_useimm;
        x_wen <= d_wen;
        x_load <= d_load;
        x_store <= d_store;
        x_branch <= d_branch;
        x_jal <= d_jal;
        x_jalr <= d_jalr;
        x_taken <= d_jal || d_branch && d_taken;
      end
      // fetch and decode
      if (x_wrong) begin
        pc <= x_next;
        d_valid <= 1'b0;
      end else if (d_go) begin
        pc <= d_target;
        d_valid <= 1'b0;
      end else if (!d_stall) begin
        d_valid <= ihit;
        d_ir <= idata;
        d_pc <= pc;
        d_taken <= bht[pc[7:2]][1];
        if (ihit) pc <= pc + 32'd4;
      end
    end
endmodule

module rv32_soc(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire [31:0] pc, idata, daddr, dwdata, cdata, imaddr, imdata, dmaddr, dmwdata, dmdata, count, retired;
  wire fetch, ihit, drd, dwr, cready, imreq, imack, dmreq, dmwe, dmack, full, busy, txd, irq;
  wire [3:0] dbe, dmbe;
  wire [15:0] sent;
  reg [31:0] result, results, cycles;
  wire io = daddr[31:28] == 4'h8;
  wire iowr = dwr && io;
  wire [31:0] iodata = daddr[3:2] == 2'd0 ? {30'd0, busy, full} : daddr[3:2] == 2'd1 ? count : daddr[3:2] == 2'd2 ? {31'd0, irq} : result;
  rv32_core core(.clk(clk), .rst(rst), .pc_f(pc), .fetch(fetch), .ihit(ihit), .idata(idata), .daddr(daddr), .drd(drd), .dwr(dwr), .dbe(dbe),
                 .dwdata(dwdata), .drdata(io ? iodata : cdata), .dready(io || cready), .retired(retired));
  rv32_icache ic(.clk(clk), .rst(rst), .pc(pc), .req(fetch), .hit(ihit), .data(idata), .mreq(imreq), .maddr(imaddr), .mack(imack), .mdata(imdata));
  rv32_dcache dc(.clk(clk), .rst(rst), .addr(daddr), .rd(drd && !io), .wr(dwr && !io), .be(dbe), .wdata(dwdata), .rdata(cdata), .ready(cready),
                 .mreq(dmreq), .mwe(dmwe), .mbe(dmbe), .maddr(dmaddr), .mwdata(dmwdata), .mack(dmack), .mdata(dmdata));
  rv32_memory ram(.clk(clk), .rst(rst), .ireq(imreq), .iaddr(imaddr), .iack(imack), .idata(imdata),
                  .dreq(dmreq), .dwe(dmwe), .dbe(dmbe), .daddr(dmaddr), .dwdata(dmwdata), .dack(dmack), .ddata(dmdata));
  rv32_uart uart(.clk(clk), .rst(rst), .wr(iowr && daddr[3:2] == 2'd0), .wdata(dwdata[7:0]), .full(full), .busy(busy), .txd(txd), .sent(sent));
  rv32_timer timer(.clk(clk), .rst(rst), .wr(iowr && daddr[3:2] == 2'd1), .wdata(dwdata), .count(count), .irq(irq));
  always @(posedge clk)
    if (rst) begin result <= 32'd0; results <= 32'd0; cycles <= 32'd0; end
    else begin
      cycles <= cycles + 32'd1;
      if (iowr && daddr[3:2] == 2'd3) begin
        result <= {result[30:0], result[31]} ^ dwdata;
        results <= results + 32'd1;
      end
    end
  assign q = sel[2:0] == 3'd0 ? result : sel[2:0] == 3'd1 ? results : sel[2:0] == 3'd2 ? retired : sel[2:0] == 3'd3 ? pc
           : sel[2:0] == 3'd4 ? {15'd0, txd, sent} : sel[2:0] == 3'd5 ? count : sel[2:0] == 3'd6 ? daddr : cycles;
endmodule
