// A cryptographic accelerator with its bus: descriptors and data in a memory, a DMA engine that reads
// them, a pipelined AES-128 (counter mode, a round a stage), an iterative SHA-256 core, queues between
// them, an arbiter, and a sequencer that makes new work of the results for ever. Written for
// tools/digital_rtl.py (crypto): another kind of design than rv32_soc.v, wide and pipelined.

module sbox(input [7:0] a, output reg [7:0] y);
  always @*
    case (a)
      8'h00: y = 8'h63; 8'h01: y = 8'h7c; 8'h02: y = 8'h77; 8'h03: y = 8'h7b;
      8'h04: y = 8'hf2; 8'h05: y = 8'h6b; 8'h06: y = 8'h6f; 8'h07: y = 8'hc5;
      8'h08: y = 8'h30; 8'h09: y = 8'h01; 8'h0a: y = 8'h67; 8'h0b: y = 8'h2b;
      8'h0c: y = 8'hfe; 8'h0d: y = 8'hd7; 8'h0e: y = 8'hab; 8'h0f: y = 8'h76;
      8'h10: y = 8'hca; 8'h11: y = 8'h82; 8'h12: y = 8'hc9; 8'h13: y = 8'h7d;
      8'h14: y = 8'hfa; 8'h15: y = 8'h59; 8'h16: y = 8'h47; 8'h17: y = 8'hf0;
      8'h18: y = 8'had; 8'h19: y = 8'hd4; 8'h1a: y = 8'ha2; 8'h1b: y = 8'haf;
      8'h1c: y = 8'h9c; 8'h1d: y = 8'ha4; 8'h1e: y = 8'h72; 8'h1f: y = 8'hc0;
      8'h20: y = 8'hb7; 8'h21: y = 8'hfd; 8'h22: y = 8'h93; 8'h23: y = 8'h26;
      8'h24: y = 8'h36; 8'h25: y = 8'h3f; 8'h26: y = 8'hf7; 8'h27: y = 8'hcc;
      8'h28: y = 8'h34; 8'h29: y = 8'ha5; 8'h2a: y = 8'he5; 8'h2b: y = 8'hf1;
      8'h2c: y = 8'h71; 8'h2d: y = 8'hd8; 8'h2e: y = 8'h31; 8'h2f: y = 8'h15;
      8'h30: y = 8'h04; 8'h31: y = 8'hc7; 8'h32: y = 8'h23; 8'h33: y = 8'hc3;
      8'h34: y = 8'h18; 8'h35: y = 8'h96; 8'h36: y = 8'h05; 8'h37: y = 8'h9a;
      8'h38: y = 8'h07; 8'h39: y = 8'h12; 8'h3a: y = 8'h80; 8'h3b: y = 8'he2;
      8'h3c: y = 8'heb; 8'h3d: y = 8'h27; 8'h3e: y = 8'hb2; 8'h3f: y = 8'h75;
      8'h40: y = 8'h09; 8'h41: y = 8'h83; 8'h42: y = 8'h2c; 8'h43: y = 8'h1a;
      8'h44: y = 8'h1b; 8'h45: y = 8'h6e; 8'h46: y = 8'h5a; 8'h47: y = 8'ha0;
      8'h48: y = 8'h52; 8'h49: y = 8'h3b; 8'h4a: y = 8'hd6; 8'h4b: y = 8'hb3;
      8'h4c: y = 8'h29; 8'h4d: y = 8'he3; 8'h4e: y = 8'h2f; 8'h4f: y = 8'h84;
      8'h50: y = 8'h53; 8'h51: y = 8'hd1; 8'h52: y = 8'h00; 8'h53: y = 8'hed;
      8'h54: y = 8'h20; 8'h55: y = 8'hfc; 8'h56: y = 8'hb1; 8'h57: y = 8'h5b;
      8'h58: y = 8'h6a; 8'h59: y = 8'hcb; 8'h5a: y = 8'hbe; 8'h5b: y = 8'h39;
      8'h5c: y = 8'h4a; 8'h5d: y = 8'h4c; 8'h5e: y = 8'h58; 8'h5f: y = 8'hcf;
      8'h60: y = 8'hd0; 8'h61: y = 8'hef; 8'h62: y = 8'haa; 8'h63: y = 8'hfb;
      8'h64: y = 8'h43; 8'h65: y = 8'h4d; 8'h66: y = 8'h33; 8'h67: y = 8'h85;
      8'h68: y = 8'h45; 8'h69: y = 8'hf9; 8'h6a: y = 8'h02; 8'h6b: y = 8'h7f;
      8'h6c: y = 8'h50; 8'h6d: y = 8'h3c; 8'h6e: y = 8'h9f; 8'h6f: y = 8'ha8;
      8'h70: y = 8'h51; 8'h71: y = 8'ha3; 8'h72: y = 8'h40; 8'h73: y = 8'h8f;
      8'h74: y = 8'h92; 8'h75: y = 8'h9d; 8'h76: y = 8'h38; 8'h77: y = 8'hf5;
      8'h78: y = 8'hbc; 8'h79: y = 8'hb6; 8'h7a: y = 8'hda; 8'h7b: y = 8'h21;
      8'h7c: y = 8'h10; 8'h7d: y = 8'hff; 8'h7e: y = 8'hf3; 8'h7f: y = 8'hd2;
      8'h80: y = 8'hcd; 8'h81: y = 8'h0c; 8'h82: y = 8'h13; 8'h83: y = 8'hec;
      8'h84: y = 8'h5f; 8'h85: y = 8'h97; 8'h86: y = 8'h44; 8'h87: y = 8'h17;
      8'h88: y = 8'hc4; 8'h89: y = 8'ha7; 8'h8a: y = 8'h7e; 8'h8b: y = 8'h3d;
      8'h8c: y = 8'h64; 8'h8d: y = 8'h5d; 8'h8e: y = 8'h19; 8'h8f: y = 8'h73;
      8'h90: y = 8'h60; 8'h91: y = 8'h81; 8'h92: y = 8'h4f; 8'h93: y = 8'hdc;
      8'h94: y = 8'h22; 8'h95: y = 8'h2a; 8'h96: y = 8'h90; 8'h97: y = 8'h88;
      8'h98: y = 8'h46; 8'h99: y = 8'hee; 8'h9a: y = 8'hb8; 8'h9b: y = 8'h14;
      8'h9c: y = 8'hde; 8'h9d: y = 8'h5e; 8'h9e: y = 8'h0b; 8'h9f: y = 8'hdb;
      8'ha0: y = 8'he0; 8'ha1: y = 8'h32; 8'ha2: y = 8'h3a; 8'ha3: y = 8'h0a;
      8'ha4: y = 8'h49; 8'ha5: y = 8'h06; 8'ha6: y = 8'h24; 8'ha7: y = 8'h5c;
      8'ha8: y = 8'hc2; 8'ha9: y = 8'hd3; 8'haa: y = 8'hac; 8'hab: y = 8'h62;
      8'hac: y = 8'h91; 8'had: y = 8'h95; 8'hae: y = 8'he4; 8'haf: y = 8'h79;
      8'hb0: y = 8'he7; 8'hb1: y = 8'hc8; 8'hb2: y = 8'h37; 8'hb3: y = 8'h6d;
      8'hb4: y = 8'h8d; 8'hb5: y = 8'hd5; 8'hb6: y = 8'h4e; 8'hb7: y = 8'ha9;
      8'hb8: y = 8'h6c; 8'hb9: y = 8'h56; 8'hba: y = 8'hf4; 8'hbb: y = 8'hea;
      8'hbc: y = 8'h65; 8'hbd: y = 8'h7a; 8'hbe: y = 8'hae; 8'hbf: y = 8'h08;
      8'hc0: y = 8'hba; 8'hc1: y = 8'h78; 8'hc2: y = 8'h25; 8'hc3: y = 8'h2e;
      8'hc4: y = 8'h1c; 8'hc5: y = 8'ha6; 8'hc6: y = 8'hb4; 8'hc7: y = 8'hc6;
      8'hc8: y = 8'he8; 8'hc9: y = 8'hdd; 8'hca: y = 8'h74; 8'hcb: y = 8'h1f;
      8'hcc: y = 8'h4b; 8'hcd: y = 8'hbd; 8'hce: y = 8'h8b; 8'hcf: y = 8'h8a;
      8'hd0: y = 8'h70; 8'hd1: y = 8'h3e; 8'hd2: y = 8'hb5; 8'hd3: y = 8'h66;
      8'hd4: y = 8'h48; 8'hd5: y = 8'h03; 8'hd6: y = 8'hf6; 8'hd7: y = 8'h0e;
      8'hd8: y = 8'h61; 8'hd9: y = 8'h35; 8'hda: y = 8'h57; 8'hdb: y = 8'hb9;
      8'hdc: y = 8'h86; 8'hdd: y = 8'hc1; 8'hde: y = 8'h1d; 8'hdf: y = 8'h9e;
      8'he0: y = 8'he1; 8'he1: y = 8'hf8; 8'he2: y = 8'h98; 8'he3: y = 8'h11;
      8'he4: y = 8'h69; 8'he5: y = 8'hd9; 8'he6: y = 8'h8e; 8'he7: y = 8'h94;
      8'he8: y = 8'h9b; 8'he9: y = 8'h1e; 8'hea: y = 8'h87; 8'heb: y = 8'he9;
      8'hec: y = 8'hce; 8'hed: y = 8'h55; 8'hee: y = 8'h28; 8'hef: y = 8'hdf;
      8'hf0: y = 8'h8c; 8'hf1: y = 8'ha1; 8'hf2: y = 8'h89; 8'hf3: y = 8'h0d;
      8'hf4: y = 8'hbf; 8'hf5: y = 8'he6; 8'hf6: y = 8'h42; 8'hf7: y = 8'h68;
      8'hf8: y = 8'h41; 8'hf9: y = 8'h99; 8'hfa: y = 8'h2d; 8'hfb: y = 8'h0f;
      8'hfc: y = 8'hb0; 8'hfd: y = 8'h54; 8'hfe: y = 8'hbb; 8'hff: y = 8'h16;
    endcase
endmodule

module sub_word(input [31:0] a, output [31:0] y);
  genvar i;
  generate for (i = 0; i < 4; i = i + 1) begin : b
    sbox s(.a(a[8 * i +: 8]), .y(y[8 * i +: 8]));
  end endgenerate
endmodule

// One round: SubBytes, ShiftRows, MixColumns (not in the last), AddRoundKey; and the next round key.
module aes_round #(parameter LAST = 0, parameter [7:0] RCON = 8'h01)
  (input clk, input rst, input en, input in_v, input [127:0] in_s, input [127:0] in_k, input [127:0] in_d,
   output reg out_v, output reg [127:0] out_s, output reg [127:0] out_k, output reg [127:0] out_d);
  wire [127:0] sb, sr, mc;
  wire [31:0] sw;
  function [7:0] twice(input [7:0] a);
    twice = {a[6:0], 1'b0} ^ (a[7] ? 8'h1b : 8'h00);
  endfunction
  function [31:0] mix(input [31:0] c);
    reg [7:0] a0, a1, a2, a3;
    begin
      {a0, a1, a2, a3} = c;
      mix = {twice(a0) ^ twice(a1) ^ a1 ^ a2 ^ a3, a0 ^ twice(a1) ^ twice(a2) ^ a2 ^ a3,
             a0 ^ a1 ^ twice(a2) ^ twice(a3) ^ a3, twice(a0) ^ a0 ^ a1 ^ a2 ^ twice(a3)};
    end
  endfunction
  genvar i;
  generate
    for (i = 0; i < 4; i = i + 1) begin : col
      sub_word s(.a(in_s[32 * i +: 32]), .y(sb[32 * i +: 32]));
      assign sr[32 * i +: 32] = {sb[32 * i + 24 +: 8], sb[32 * ((i + 3) % 4) + 16 +: 8], sb[32 * ((i + 2) % 4) + 8 +: 8], sb[32 * ((i + 1) % 4) +: 8]};
      assign mc[32 * i +: 32] = LAST ? sr[32 * i +: 32] : mix(sr[32 * i +: 32]);
    end
  endgenerate
  sub_word ks(.a({in_k[23:0], in_k[31:24]}), .y(sw));
  wire [31:0] k3 = in_k[127:96] ^ sw ^ {RCON, 24'd0}, k2 = in_k[95:64] ^ k3, k1 = in_k[63:32] ^ k2, k0 = in_k[31:0] ^ k1;
  always @(posedge clk)
    if (rst) begin out_v <= 1'b0; out_s <= 128'd0; out_k <= 128'd0; out_d <= 128'd0; end
    else if (en) begin
      out_v <= in_v;
      if (in_v) begin
        out_s <= mc ^ {k3, k2, k1, k0};
        out_k <= {k3, k2, k1, k0};
        out_d <= in_d;
      end
    end
endmodule

module aes_ctr(input clk, input rst, input en, input in_v, input [127:0] ctr, input [127:0] key, input [127:0] data, output out_v, output [127:0] out);
  wire [10:0] v;
  wire [127:0] s [0:10], k [0:10], d [0:10];
  assign v[0] = in_v, s[0] = ctr ^ key, k[0] = key, d[0] = data;
  localparam [79:0] RC = 80'h36_1b_80_40_20_10_08_04_02_01;
  genvar i;
  generate for (i = 0; i < 10; i = i + 1) begin : r
    aes_round #(.LAST(i == 9), .RCON(RC[8 * i +: 8])) u(.clk(clk), .rst(rst), .en(en), .in_v(v[i]), .in_s(s[i]), .in_k(k[i]), .in_d(d[i]),
                                                        .out_v(v[i + 1]), .out_s(s[i + 1]), .out_k(k[i + 1]), .out_d(d[i + 1]));
  end endgenerate
  assign out_v = v[10], out = s[10] ^ d[10];
endmodule

module sha256(input clk, input rst, input start, input first, input [511:0] block, output reg busy, output reg done, output [255:0] digest);
  reg [31:0] a, b, c, d, e, f, g, h, h0, h1, h2, h3, h4, h5, h6, h7;
  reg [511:0] w;
  reg [6:0] t;
  reg [31:0] k;
  function [31:0] ror(input [31:0] x, input [4:0] n);
    ror = (x >> n) | (x << (6'd32 - {1'b0, n}));
  endfunction
  always @*
    case (t[5:0])
      6'd0: k = 32'h428a2f98; 6'd1: k = 32'h71374491;
      6'd2: k = 32'hb5c0fbcf; 6'd3: k = 32'he9b5dba5;
      6'd4: k = 32'h3956c25b; 6'd5: k = 32'h59f111f1;
      6'd6: k = 32'h923f82a4; 6'd7: k = 32'hab1c5ed5;
      6'd8: k = 32'hd807aa98; 6'd9: k = 32'h12835b01;
      6'd10: k = 32'h243185be; 6'd11: k = 32'h550c7dc3;
      6'd12: k = 32'h72be5d74; 6'd13: k = 32'h80deb1fe;
      6'd14: k = 32'h9bdc06a7; 6'd15: k = 32'hc19bf174;
      6'd16: k = 32'he49b69c1; 6'd17: k = 32'hefbe4786;
      6'd18: k = 32'h0fc19dc6; 6'd19: k = 32'h240ca1cc;
      6'd20: k = 32'h2de92c6f; 6'd21: k = 32'h4a7484aa;
      6'd22: k = 32'h5cb0a9dc; 6'd23: k = 32'h76f988da;
      6'd24: k = 32'h983e5152; 6'd25: k = 32'ha831c66d;
      6'd26: k = 32'hb00327c8; 6'd27: k = 32'hbf597fc7;
      6'd28: k = 32'hc6e00bf3; 6'd29: k = 32'hd5a79147;
      6'd30: k = 32'h06ca6351; 6'd31: k = 32'h14292967;
      6'd32: k = 32'h27b70a85; 6'd33: k = 32'h2e1b2138;
      6'd34: k = 32'h4d2c6dfc; 6'd35: k = 32'h53380d13;
      6'd36: k = 32'h650a7354; 6'd37: k = 32'h766a0abb;
      6'd38: k = 32'h81c2c92e; 6'd39: k = 32'h92722c85;
      6'd40: k = 32'ha2bfe8a1; 6'd41: k = 32'ha81a664b;
      6'd42: k = 32'hc24b8b70; 6'd43: k = 32'hc76c51a3;
      6'd44: k = 32'hd192e819; 6'd45: k = 32'hd6990624;
      6'd46: k = 32'hf40e3585; 6'd47: k = 32'h106aa070;
      6'd48: k = 32'h19a4c116; 6'd49: k = 32'h1e376c08;
      6'd50: k = 32'h2748774c; 6'd51: k = 32'h34b0bcb5;
      6'd52: k = 32'h391c0cb3; 6'd53: k = 32'h4ed8aa4a;
      6'd54: k = 32'h5b9cca4f; 6'd55: k = 32'h682e6ff3;
      6'd56: k = 32'h748f82ee; 6'd57: k = 32'h78a5636f;
      6'd58: k = 32'h84c87814; 6'd59: k = 32'h8cc70208;
      6'd60: k = 32'h90befffa; 6'd61: k = 32'ha4506ceb;
      6'd62: k = 32'hbef9a3f7; 6'd63: k = 32'hc67178f2;
    endcase
  wire [31:0] s1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25), ch = (e & f) ^ (~e & g), t1 = h + s1 + ch + k + w[511:480];
  wire [31:0] s0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22), maj = (a & b) ^ (a & c) ^ (b & c), t2 = s0 + maj;
  wire [31:0] w1 = w[479:448], w14 = w[63:32], w9 = w[223:192];
  wire [31:0] wn = w[511:480] + (ror(w1, 7) ^ ror(w1, 18) ^ (w1 >> 3)) + w9 + (ror(w14, 17) ^ ror(w14, 19) ^ (w14 >> 10));
  assign digest = {h0, h1, h2, h3, h4, h5, h6, h7};
  always @(posedge clk)
    if (rst) begin
      busy <= 1'b0; done <= 1'b0; t <= 7'd0; w <= 512'd0;
      {a, b, c, d, e, f, g, h} <= 256'd0;
      {h0, h1, h2, h3, h4, h5, h6, h7} <= 256'd0;
    end else begin
      done <= 1'b0;
      if (start && !busy) begin
        busy <= 1'b1; t <= 7'd0; w <= block;
        if (first) begin
          {h0, h1, h2, h3, h4, h5, h6, h7} <= 256'h6a09e667_bb67ae85_3c6ef372_a54ff53a_510e527f_9b05688c_1f83d9ab_5be0cd19;
          {a, b, c, d, e, f, g, h} <= 256'h6a09e667_bb67ae85_3c6ef372_a54ff53a_510e527f_9b05688c_1f83d9ab_5be0cd19;
        end else {a, b, c, d, e, f, g, h} <= {h0, h1, h2, h3, h4, h5, h6, h7};
      end else if (busy && t[6]) begin
        busy <= 1'b0; done <= 1'b1;
        h0 <= h0 + a; h1 <= h1 + b; h2 <= h2 + c; h3 <= h3 + d; h4 <= h4 + e; h5 <= h5 + f; h6 <= h6 + g; h7 <= h7 + h;
      end else if (busy) begin
        h <= g; g <= f; f <= e; e <= d + t1; d <= c; c <= b; b <= a; a <= t1 + t2;
        w <= {w[479:0], wn};
        t <= t + 7'd1;
      end
    end
endmodule

module fifo #(parameter W = 128, parameter A = 3)
  (input clk, input rst, input push, input [W-1:0] din, input pop, output [W-1:0] dout, output empty, output full, output [A:0] used);
  reg [W-1:0] mem [0:(1 << A)-1];
  reg [A:0] wp, rp;
  assign used = wp - rp, empty = wp == rp, full = used[A], dout = mem[rp[A-1:0]];
  always @(posedge clk)
    if (rst) begin wp <= 0; rp <= 0; end
    else begin
      if (push && !full) begin mem[wp[A-1:0]] <= din; wp <= wp + 1'b1; end
      if (pop && !empty) rp <= rp + 1'b1;
    end
endmodule

// 16 KB, a word a cycle, byte enables, two masters: the DMA first, the processor's side when it is idle.
module ram(input clk, input rst, input a_req, input a_we, input [11:0] a_addr, input [31:0] a_wdata, output a_ack, output reg a_rv,
           input b_req, input b_we, input [11:0] b_addr, input [31:0] b_wdata, output b_ack, output reg b_rv, output reg [31:0] rdata);
  reg [31:0] mem [0:4095];
  integer i;
  initial for (i = 0; i < 4096; i = i + 1) mem[i] = i * 32'h9e3779b1 ^ 32'h5bd1e995;
  wire req = a_req | b_req, we = a_req ? a_we : b_we;
  wire [11:0] addr = a_req ? a_addr : b_addr;
  assign a_ack = a_req, b_ack = b_req & !a_req;
  always @(posedge clk) begin
    if (req && we) mem[addr] <= a_req ? a_wdata : b_wdata;
    if (req && !we) rdata <= mem[addr];
    a_rv <= !rst && a_req && !a_we;
    b_rv <= !rst && b_req && !b_we;
  end
endmodule

// Descriptors of four words: {op, blocks}, source, destination, next. op 1: AES-CTR, 2: SHA-256.
module dma(input clk, input rst, input go, input [11:0] head, output reg idle, output reg [31:0] jobs,
           output reg req, output reg we, output reg [11:0] addr, output reg [31:0] wdata, input ack, input rv, input [31:0] rdata,
           output reg aes_push, output reg [127:0] aes_in, input aes_room, input aes_empty, input [127:0] aes_out, output aes_pop,
           output reg sha_start, output reg sha_first, output reg [511:0] sha_block, input sha_busy, input sha_done, input [255:0] digest);
  localparam IDLE = 0, DESC = 1, DWAIT = 2, READ = 3, RWAIT = 4, SHA = 5, SWAIT = 6, STORE = 7, NEXT = 8, DRAIN = 9;
  reg [3:0] state;
  reg [11:0] desc, src, dst, nxt;
  reg [7:0] op, blocks, sent, got;
  reg [3:0] n, m, wn;
  reg [127:0] hold;
  reg [2:0] left;
  reg [255:0] dig;
  assign aes_pop = !aes_empty && left == 3'd0 && op == 8'd1;
  wire more = sent != blocks;
  always @(posedge clk)
    if (rst) begin
      state <= IDLE; req <= 1'b0; we <= 1'b0; addr <= 0; wdata <= 0; idle <= 1'b1; jobs <= 0; aes_push <= 1'b0; aes_in <= 0; sha_start <= 1'b0; sha_first <= 1'b0; sha_block <= 0;
      desc <= 0; src <= 0; dst <= 0; nxt <= 0; op <= 0; blocks <= 0; sent <= 0; got <= 0; n <= 0; m <= 0; wn <= 0; hold <= 0; left <= 0; dig <= 0;
    end else begin
      aes_push <= 1'b0;
      sha_start <= 1'b0;
      if (aes_pop) begin hold <= aes_out; left <= 3'd4; end
      case (state)
        IDLE: if (go) begin desc <= head; state <= DESC; idle <= 1'b0; n <= 0; m <= 0; req <= 1'b1; we <= 1'b0; addr <= head; end
        DESC, READ: begin   // words out, one a cycle; the words that come back are counted by m
          if (ack) begin
            n <= n + 4'd1;
            addr <= addr + 12'd1;
            if (n == (state == DESC || op == 8'd1 ? 4'd3 : 4'd15)) begin req <= 1'b0; state <= state == DESC ? DWAIT : RWAIT; end
          end
        end
        SHA: if (!sha_busy && !sha_start) begin sha_start <= 1'b1; sha_first <= sent == 8'd1; state <= SWAIT; end
        SWAIT: if (sha_done) begin
          dig <= digest;
          if (more) begin state <= READ; req <= 1'b1; we <= 1'b0; addr <= src; n <= 0; m <= 0; end
          else begin state <= STORE; wn <= 4'd0; end
        end
        STORE: begin
          req <= 1'b1; we <= 1'b1; addr <= dst + {8'd0, wn}; wdata <= dig[255:224]; dig <= {dig[223:0], 32'd0}; wn <= wn + 4'd1;
          if (wn == 4'd8) begin req <= 1'b0; we <= 1'b0; state <= NEXT; end
        end
        DRAIN: begin   // cipher text back to the memory
          if (left != 3'd0) begin
            req <= 1'b1; we <= 1'b1; addr <= dst; wdata <= hold[127:96]; hold <= {hold[95:0], 32'd0}; dst <= dst + 12'd1; left <= left - 3'd1;
            if (left == 3'd1) got <= got + 8'd1;
          end else begin
            req <= 1'b0; we <= 1'b0;
            if (got == blocks) state <= NEXT;
            else if (aes_empty && more && got + 8'd4 > sent) begin state <= READ; req <= 1'b1; addr <= src; n <= 0; m <= 0; end
          end
        end
        NEXT: begin jobs <= jobs + 1; if (nxt != 0) begin desc <= nxt; state <= DESC; n <= 0; m <= 0; req <= 1'b1; we <= 1'b0; addr <= nxt; end else begin state <= IDLE; idle <= 1'b1; end end
        default: ;
      endcase
      if (rv) begin
        m <= m + 4'd1;
        if (state == DESC || state == DWAIT) begin
          case (m[1:0])
            0: begin op <= rdata[15:8]; blocks <= rdata[7:0]; end
            1: src <= rdata[11:0];
            2: dst <= rdata[11:0];
            3: begin nxt <= rdata[11:0]; sent <= 0; got <= 0; state <= READ; req <= 1'b1; we <= 1'b0; addr <= src; n <= 0; m <= 0; end
          endcase
        end else if (op == 8'd1) begin
          aes_in <= {aes_in[95:0], rdata};
          if (m[1:0] == 2'd3) begin
            aes_push <= 1'b1; sent <= sent + 8'd1; src <= src + 12'd4;
            if (sent + 8'd1 != blocks && sent[1:0] != 2'd3 && aes_room) begin state <= READ; req <= 1'b1; we <= 1'b0; addr <= src + 12'd4; n <= 0; m <= 0; end
            else state <= DRAIN;
          end
        end else begin
          sha_block <= {sha_block[479:0], rdata};
          if (m == 4'd15) begin sent <= sent + 8'd1; src <= src + 12'd16; state <= SHA; end
        end
      end
    end
endmodule

// Writes the descriptors through the slow side of the memory, starts the DMA, waits, reads back what
// it made and folds it into the next round's descriptors.
module sequencer(input clk, input rst, output reg req, output reg we, output reg [11:0] addr, output reg [31:0] wdata, input ack, input rv, input [31:0] rdata,
                 output reg go, input idle, output reg [127:0] key, output reg [31:0] sum, output reg [31:0] rounds);
  reg [2:0] state;
  reg [4:0] i;
  reg [31:0] w;
  always @*
    case (i)   // three jobs: a cipher, a digest, a longer cipher
      0: w = {16'd0, 8'd1, 4'd0, 2'd1, sum[1:0]};  1: w = 32'h100 + {24'd0, sum[7:2], 2'd0};  2: w = 32'h800; 3: w = 32'd20;
      4: w = {16'd0, 8'd2, 6'd0, sum[8], 1'b1};    5: w = 32'h800; 6: w = 32'h400; 7: w = 32'd24;
      8: w = {16'd0, 8'd1, 2'd0, sum[13:10], 2'd3}; 9: w = 32'h200 + {24'd0, sum[21:16], 2'd0}; 10: w = 32'hc00; default: w = 32'd0;
    endcase
  always @(posedge clk)
    if (rst) begin state <= 0; i <= 0; req <= 1'b0; we <= 1'b0; addr <= 0; wdata <= 0; go <= 1'b0; key <= 128'h2b7e151628aed2a6abf7158809cf4f3c; sum <= 32'd1; rounds <= 0; end
    else begin
      go <= 1'b0;
      case (state)
        0: begin req <= 1'b1; we <= 1'b1; addr <= 12'd16 + {7'd0, i}; wdata <= w; state <= 1; end
        1: if (ack) begin req <= 1'b0; we <= 1'b0; i <= i + 5'd1; state <= i == 5'd11 ? 3'd2 : 3'd0; end
        2: begin go <= 1'b1; state <= 3; end
        3: if (idle && !go) begin state <= 4; i <= 0; end
        4: begin req <= 1'b1; addr <= i[3] ? 12'hc00 + {7'd0, i[2:0], 2'd0} : 12'h400 + {7'd0, i}; state <= 5; end
        5: if (ack) begin req <= 1'b0; state <= 6; end
        6: if (rv) begin
          sum <= {sum[30:0], sum[31]} + (rdata ^ 32'h9e3779b9);
          key <= {key[95:0], key[127:96] ^ rdata};
          i <= i + 5'd1;
          if (i == 5'd15) begin rounds <= rounds + 1; i <= 0; state <= 0; end else state <= 4;
        end
        default: state <= 0;
      endcase
    end
endmodule

module crypto_soc(input clk, input rst, input [31:0] sel, output [31:0] q);
  wire areq, awe, aack, arv, breq, bwe, back, brv, go, idle, apush, aroom, pempty, pfull, cempty, cfull, sstart, sfirst, sbusy, sdone, ov, apop;
  wire [11:0] aaddr, baddr;
  wire [31:0] awdata, bwdata, rdata, jobs, sum, rounds;
  wire [127:0] ain, pdata, odata, cdata, key;
  wire [511:0] sblock;
  wire [255:0] digest;
  wire [3:0] pused;
  wire [4:0] cused;
  reg [127:0] ctr;
  reg [31:0] cycles;
  sequencer seq(.clk(clk), .rst(rst), .req(breq), .we(bwe), .addr(baddr), .wdata(bwdata), .ack(back), .rv(brv), .rdata(rdata), .go(go), .idle(idle), .key(key), .sum(sum), .rounds(rounds));
  ram mem(.clk(clk), .rst(rst), .a_req(areq), .a_we(awe), .a_addr(aaddr), .a_wdata(awdata), .a_ack(aack), .a_rv(arv),
          .b_req(breq), .b_we(bwe), .b_addr(baddr), .b_wdata(bwdata), .b_ack(back), .b_rv(brv), .rdata(rdata));
  dma d(.clk(clk), .rst(rst), .go(go), .head(12'd16), .idle(idle), .jobs(jobs), .req(areq), .we(awe), .addr(aaddr), .wdata(awdata), .ack(aack), .rv(arv), .rdata(rdata),
        .aes_push(apush), .aes_in(ain), .aes_room(!pfull), .aes_empty(cempty), .aes_out(cdata), .aes_pop(apop),
        .sha_start(sstart), .sha_first(sfirst), .sha_block(sblock), .sha_busy(sbusy), .sha_done(sdone), .digest(digest));
  fifo #(.W(128), .A(3)) plain(.clk(clk), .rst(rst), .push(apush), .din(ain), .pop(!pempty), .dout(pdata), .empty(pempty), .full(pfull), .used(pused));
  aes_ctr aes(.clk(clk), .rst(rst), .en(1'b1), .in_v(!pempty), .ctr(ctr), .key(key), .data(pdata), .out_v(ov), .out(odata));
  fifo #(.W(128), .A(4)) cipher(.clk(clk), .rst(rst), .push(ov), .din(odata), .pop(apop), .dout(cdata), .empty(cempty), .full(cfull), .used(cused));
  sha256 sha(.clk(clk), .rst(rst), .start(sstart), .first(sfirst), .block(sblock), .busy(sbusy), .done(sdone), .digest(digest));
  always @(posedge clk)
    if (rst) begin ctr <= 128'hf0f1f2f3f4f5f6f7f8f9fafbfcfdfeff; cycles <= 0; end
    else begin
      cycles <= cycles + 1;
      if (!pempty) ctr <= ctr + 1;
    end
  assign q = sel[2:0] == 0 ? sum : sel[2:0] == 1 ? rounds : sel[2:0] == 2 ? jobs : sel[2:0] == 3 ? ctr[31:0] : sel[2:0] == 4 ? digest[31:0] : sel[2:0] == 5 ? {pused, cused, 23'd0} : sel[2:0] == 6 ? key[31:0] : cycles;
endmodule
