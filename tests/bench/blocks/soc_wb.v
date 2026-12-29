// peripherals on a Wishbone bus: address decoder, GPIO, two timers with prescalers, a UART transmitter with FIFO, an interrupt controller, a bus master
module wb_gpio (input clk, input rst, input [3:0] adr, input [31:0] dat_i, output reg [31:0] dat_o, input we, input stb, output reg ack, input [31:0] pad_i, output [31:0] pad_o, output irq);
  reg [31:0] out, oe, ie, last, st;
  assign pad_o = out & oe, irq = |(st & ie);
  always @(posedge clk) if (rst) begin out <= 0; oe <= 0; ie <= 0; last <= 0; st <= 0; ack <= 0; dat_o <= 0; end
    else begin
      ack <= stb & ~ack;  last <= pad_i;  st <= st | (pad_i ^ last);
      if (stb & ~ack) begin
        if (we) case (adr[3:2]) 2'd0: out <= dat_i; 2'd1: oe <= dat_i; 2'd2: ie <= dat_i; 2'd3: st <= st & ~dat_i; endcase
        case (adr[3:2]) 2'd0: dat_o <= pad_i; 2'd1: dat_o <= oe; 2'd2: dat_o <= ie; 2'd3: dat_o <= st; endcase
      end
    end
endmodule
module wb_timer (input clk, input rst, input [3:0] adr, input [31:0] dat_i, output reg [31:0] dat_o, input we, input stb, output reg ack, output reg irq);
  reg [31:0] cnt, cmp;  reg [15:0] pre, div;  reg en, reload;
  wire tick = pre == div;
  always @(posedge clk) if (rst) begin cnt <= 0; cmp <= 32'hFFFF; pre <= 0; div <= 0; en <= 0; reload <= 0; ack <= 0; irq <= 0; dat_o <= 0; end
    else begin
      ack <= stb & ~ack;
      if (en) begin
        pre <= tick ? 16'd0 : pre + 16'd1;
        if (tick) begin if (cnt >= cmp) begin irq <= 1'b1; cnt <= 0; if (!reload) en <= 1'b0; end else cnt <= cnt + 32'd1; end
      end
      if (stb & ~ack & we) case (adr[3:2]) 2'd0: cnt <= dat_i; 2'd1: cmp <= dat_i; 2'd2: {reload, en, div} <= {dat_i[17:16], dat_i[15:0]}; 2'd3: irq <= 1'b0; endcase
      if (stb & ~ack) dat_o <= adr[3:2] == 0 ? cnt : adr[3:2] == 1 ? cmp : adr[3:2] == 2 ? {14'd0, reload, en, div} : {31'd0, irq};
    end
endmodule
module wb_uart_tx (input clk, input rst, input [3:0] adr, input [31:0] dat_i, output [31:0] dat_o, input we, input stb, output reg ack, output reg txd, output irq);
  reg [7:0] fifo [0:15];  reg [4:0] wp, rp;  reg [9:0] sh;  reg [3:0] n;  reg [7:0] baud;
  wire empty = wp == rp, full = wp[4] != rp[4] && wp[3:0] == rp[3:0];
  assign dat_o = {22'd0, full, empty, 3'd0, wp - rp}, irq = empty;
  always @(posedge clk) if (rst) begin wp <= 0; rp <= 0; sh <= 10'h3FF; n <= 0; baud <= 0; txd <= 1; ack <= 0; end
    else begin
      ack <= stb & ~ack;
      if (stb & ~ack & we & ~full) begin fifo[wp[3:0]] <= dat_i[7:0]; wp <= wp + 5'd1; end
      if (baud != 0) baud <= baud - 8'd1;
      else begin
        baud <= 8'd6;  txd <= sh[0];
        if (n != 0) begin n <= n - 4'd1; sh <= {1'b1, sh[9:1]}; end
        else if (!empty) begin sh <= {1'b1, fifo[rp[3:0]], 1'b0}; rp <= rp + 5'd1; n <= 4'd10; end
      end
    end
endmodule
module wb_intc (input clk, input rst, input [3:0] adr, input [31:0] dat_i, output reg [31:0] dat_o, input we, input stb, output reg ack, input [7:0] src, output reg [3:0] vec, output reg irq);
  reg [7:0] mask;  integer i;  wire [7:0] p = src & mask;
  always @(*) begin vec = 4'd15; for (i = 7; i >= 0; i = i - 1) if (p[i]) vec = i; end
  always @(posedge clk) if (rst) begin mask <= 0; ack <= 0; irq <= 0; dat_o <= 0; end
    else begin ack <= stb & ~ack; irq <= |p; if (stb & we & ~ack) mask <= dat_i[7:0]; dat_o <= adr[2] ? {24'd0, src} : {28'd0, vec}; end
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] adr, dat_w;  reg we, cyc;  reg [31:0] dat_r;  reg ack;
  reg [31:0] prog [0:63];  reg [5:0] pc;  reg [31:0] sum, l;  integer i;
  wire [4:0] stb;  wire [4:0] acks;  wire [31:0] r0, r1, r2, r3, r4, po;  wire t0, t1, gi, ui, tx, irq;  wire [3:0] vec;
  assign stb = cyc ? 5'd1 << adr[10:8] : 5'd0;
  always @* case (adr[10:8]) 3'd0: dat_r = r0; 3'd1: dat_r = r1; 3'd2: dat_r = r2; 3'd3: dat_r = r3; 3'd4: dat_r = r4; default: dat_r = 32'hDEADBEEF; endcase
  always @* ack = |(acks & stb) | (cyc & adr[10:8] > 4);
  wb_gpio  u0 (clk, rst, adr[3:0], dat_w, r0, we, stb[0], acks[0], {l[15:0] & {16{l[31:28] == 0}}, po[15:0]}, po, gi);
  wb_timer u1 (clk, rst, adr[3:0], dat_w, r1, we, stb[1], acks[1], t0);
  wb_timer u2 (clk, rst, adr[3:0], dat_w, r2, we, stb[2], acks[2], t1);
  wb_uart_tx u3 (clk, rst, adr[3:0], dat_w, r3, we, stb[3], acks[3], tx, ui);
  wb_intc  u4 (clk, rst, adr[3:0], dat_w, r4, we, stb[4], acks[4], {4'd0, ui, t1, t0, gi}, vec, irq);
  initial begin   // {write, address, data}
    for (i = 0; i < 64; i = i + 1) prog[i] = {i[0], 3'd0, 1'b0, i[4:2] % 3'd5, i[1:0], 2'b00, 20'd0} | i * 32'h11;
    prog[0] = 32'h8_10_40025; prog[1] = 32'h8_11_80000 | 20'h00025; prog[2] = 32'h81830003; prog[3] = 32'h82430011; prog[4] = 32'h82830001; prog[5] = 32'h8400000F;
  end
  always @(posedge clk)
    if (rst) begin adr <= 0; dat_w <= 0; we <= 0; cyc <= 0; pc <= 0; sum <= 0; l <= 32'h5EED; end
    else begin
      l <= {l[30:0], l[31] ^ l[21] ^ l[1] ^ l[0]};
      if (!cyc) begin cyc <= 1'b1; we <= prog[pc][31]; adr <= {21'd0, prog[pc][26:24], 4'd0, prog[pc][23:20]}; dat_w <= {12'd0, prog[pc][19:0]} ^ (pc > 6 ? {24'd0, l[7:0]} : 32'd0); end
      else if (ack) begin cyc <= 1'b0; pc <= pc + 1; if (!we) sum <= {sum[30:0], sum[31]} ^ dat_r; end
      if (irq) sum <= sum + {28'd0, vec};
    end
  assign q = sum ^ {po[15:0], 15'd0, tx};
endmodule
