// an SPI master with programmable divider and mode, a flash-like slave, and a JTAG TAP controller scanned by a bit-banging sequencer
module spi_master (
  input clk, input rst_n, input start, input [7:0] div, input cpol, input cpha, input [7:0] tx, output reg [7:0] rx, output reg busy, output reg done,
  output reg sck, output reg mosi, input miso);
  reg [7:0] cnt;  reg [4:0] edges;  reg [7:0] sh;
  wire tick = cnt == 0;
  always @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      cnt <= 8'd0; edges <= 5'd0; sh <= 8'd0; rx <= 8'd0; busy <= 1'b0; done <= 1'b0; sck <= 1'b0; mosi <= 1'b0;
    end else begin
      done <= 1'b0;
      if (!busy) begin
        sck <= cpol;
        if (start) begin
          busy <= 1'b1; cnt <= div; edges <= 5'd16; sh <= tx;
          if (!cpha) mosi <= tx[7];
        end
      end else if (!tick) begin
        cnt <= cnt - 8'd1;
      end else begin
        cnt <= div;
        if (edges != 0) begin
          sck <= ~sck;
          edges <= edges - 5'd1;
          if (edges[0] ^ cpha) begin                 // shift out
            if (cpha) begin mosi <= sh[7]; sh <= {sh[6:0], 1'b0}; end
            else begin mosi <= sh[6]; sh <= {sh[6:0], 1'b0}; end
          end else rx <= {rx[6:0], miso};            // sample
        end else begin busy <= 1'b0; done <= 1'b1; end
      end
    end
  end
endmodule

// sampled by the system clock, as small slaves are
module spi_flash (input clk, input rst_n, input cs_n, input sck, input mosi, output reg miso);
  reg [7:0] rom [0:255];  reg [2:0] sck_s;  reg [2:0] bitc;  reg [7:0] sh, addr, out;  reg [1:0] phase;
  integer i;
  initial for (i = 0; i < 256; i = i + 1) rom[i] = i * 8'd73 + 8'd41;
  wire rise = sck_s[2:1] == 2'b01, fall = sck_s[2:1] == 2'b10;
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin sck_s <= 0; bitc <= 0; sh <= 0; addr <= 0; out <= 0; phase <= 0; miso <= 0; end
    else begin
      sck_s <= {sck_s[1:0], sck};
      if (cs_n) begin bitc <= 0; phase <= 0; end
      else begin
        if (rise) begin
          sh <= {sh[6:0], mosi}; bitc <= bitc + 1;
          if (bitc == 3'd7)
            case (phase)
              2'd0: if ({sh[6:0], mosi} == 8'h03) phase <= 2'd1;
              2'd1: begin addr <= {sh[6:0], mosi}; out <= rom[{sh[6:0], mosi}]; phase <= 2'd2; end
              2'd2: begin addr <= addr + 1; out <= rom[addr + 8'd1]; end
              default: ;
            endcase
        end
        if (fall) begin miso <= out[7]; if (phase == 2'd2 && bitc != 0) out <= {out[6:0], 1'b0}; end
      end
    end
endmodule

module tap (input tck, input rst, input tms, input tdi, output reg tdo, output reg [15:0] user, output [3:0] st);
  parameter TLR = 4'hF, RTI = 4'hC, SDS = 4'h7, CDR = 4'h6, SDR = 4'h2, E1D = 4'h1, PDR = 4'h3, E2D = 4'h0, UDR = 4'h5,
            SIS = 4'h4, CIR = 4'hE, SIR = 4'hA, E1I = 4'h9, PIR = 4'hB, E2I = 4'h8, UIR = 4'hD;
  reg [3:0] state, next;  reg [3:0] ir, ir_sh;  reg [31:0] dr;
  assign st = state;
  always @(*)
    case (state)
      TLR: next = tms ? TLR : RTI;
      RTI: next = tms ? SDS : RTI;
      SDS: next = tms ? SIS : CDR;
      CDR: next = tms ? E1D : SDR;
      SDR: next = tms ? E1D : SDR;
      E1D: next = tms ? UDR : PDR;
      PDR: next = tms ? E2D : PDR;
      E2D: next = tms ? UDR : SDR;
      UDR: next = tms ? SDS : RTI;
      SIS: next = tms ? TLR : CIR;
      CIR: next = tms ? E1I : SIR;
      SIR: next = tms ? E1I : SIR;
      E1I: next = tms ? UIR : PIR;
      PIR: next = tms ? E2I : PIR;
      E2I: next = tms ? UIR : SIR;
      UIR: next = tms ? SDS : RTI;
    endcase
  always @(posedge tck) if (rst) state <= TLR; else state <= next;
  always @(posedge tck)
    if (rst) begin ir <= 4'b0001; ir_sh <= 0; dr <= 0; user <= 0; end
    else case (state)
      TLR: ir <= 4'b0001;
      CIR: ir_sh <= 4'b0101;
      SIR: ir_sh <= {tdi, ir_sh[3:1]};
      UIR: ir <= ir_sh;
      CDR: dr <= ir == 4'b0001 ? 32'h149511C3 : ir == 4'b1000 ? {16'd0, user} : 32'd0;
      SDR: case (ir) 4'b0001: dr <= {tdi, dr[31:1]}; 4'b1000: dr <= {16'd0, tdi, dr[15:1]}; default: dr <= {31'd0, tdi}; endcase
      UDR: if (ir == 4'b1000) user <= dr[15:0];
      default: ;
    endcase
  always @(negedge tck) tdo <= state == SIR ? ir_sh[0] : dr[0];
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] sum;  reg [7:0] a;  reg [2:0] byte_no;  reg cs_n, start;  wire [7:0] rx;  wire busy, done, sck, mosi, miso;
  wire [7:0] tx = byte_no == 0 ? 8'h03 : byte_no == 1 ? a : 8'h00;
  spi_master u_m (.clk(clk), .rst_n(~rst), .start(start), .div(8'd3), .cpol(1'b0), .cpha(1'b0), .tx(tx), .rx(rx), .busy(busy), .done(done), .sck(sck), .mosi(mosi), .miso(miso));
  spi_flash u_f (.clk(clk), .rst_n(~rst), .cs_n(cs_n), .sck(sck), .mosi(mosi), .miso(miso));
  always @(posedge clk)
    if (rst) begin sum <= 0; a <= 0; byte_no <= 0; cs_n <= 1; start <= 0; end
    else begin
      start <= 1'b0;
      if (cs_n) begin cs_n <= 1'b0; start <= 1'b1; end
      else if (done) begin
        if (byte_no >= 2) sum <= {sum[23:0], sum[31:24]} ^ {24'd0, rx} ^ sum << 3;
        byte_no <= byte_no == 5 ? 0 : byte_no + 1;
        if (byte_no == 5) begin cs_n <= 1'b1; a <= a + 8'd29; end else start <= 1'b1;
      end
    end
  // the scan pattern: a small microprogram of tms and tdi
  reg [5:0] pc;  reg [15:0] pat;  wire tdo;  wire [15:0] user;  wire [3:0] st;  reg [31:0] scan;
  wire [63:0] tms_rom = 64'b0000_0110_0000_0000_0000_0000_1000_0110_0011_0000_0000_0000_0000_1000_1100_0001;
  tap u_tap (.tck(clk), .rst(rst), .tms(tms_rom[pc]), .tdi(pat[0]), .tdo(tdo), .user(user), .st(st));
  always @(posedge clk) if (rst) begin pc <= 0; pat <= 16'hBEEF; scan <= 0; end else begin pc <= pc + 1; pat <= {pat[0] ^ pat[2] ^ pat[3] ^ pat[5], pat[15:1]}; scan <= {scan[30:0], tdo ^ scan[31]}; end
  assign q = sum ^ scan ^ {user, 12'd0, st};
endmodule
