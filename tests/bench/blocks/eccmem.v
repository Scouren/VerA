// a memory with SECDED (72, 64) words: encoder and corrector as functions, single and double errors put in, a scrubber that walks the memory
module ecc_enc (input [63:0] d, output [7:0] c);
  function [7:0] check(input [63:0] x);
    integer i, p;  reg [6:0] pos;
    begin
      check = 0;  pos = 3;
      for (i = 0; i < 64; i = i + 1) begin
        for (p = 0; p < 7; p = p + 1) if (pos[p]) check[p] = check[p] ^ x[i];
        pos = pos + 1;
        while ((pos & (pos - 1)) == 0) pos = pos + 1;
      end
      check[7] = ^x ^ ^check[6:0];
    end
  endfunction
  assign c = check(d);
endmodule

module ecc_dec (input [63:0] d, input [7:0] c, output reg [63:0] q, output reg single, output reg double);
  wire [7:0] again;  wire [6:0] syn = again[6:0] ^ c[6:0];  wire odd = ^d ^ ^c;
  ecc_enc u (.d(d), .c(again));
  integer i;  reg [6:0] pos;
  always @* begin
    q = d;  pos = 3;
    single = odd;
    double = !odd && syn != 0;
    for (i = 0; i < 64; i = i + 1) begin
      if (odd && syn == pos) q[i] = ~d[i];
      pos = pos + 1;
      while ((pos & (pos - 1)) == 0) pos = pos + 1;
    end
  end
endmodule

module ecc_ram #(parameter LOG = 9) (
  input clk, input rst, input we, input [LOG-1:0] wa, input [63:0] wd, input [71:0] flip, input re, input [LOG-1:0] ra,
  output reg [63:0] rd, output reg rv, output reg err1, output reg err2, output reg [15:0] fixed);
  reg [71:0] mem [0:(1<<LOG)-1];  integer i;
  reg [71:0] raw;  reg raw_v, raw_s;  reg [LOG-1:0] raw_a, scrub;
  wire [7:0] ec;  wire [63:0] dq;  wire s, d;
  initial for (i = 0; i < (1 << LOG); i = i + 1) mem[i] = 72'd0;
  ecc_enc u_e (.d(we ? wd : dq), .c(ec));
  ecc_dec u_d (.d(raw[63:0]), .c(raw[71:64]), .q(dq), .single(s), .double(d));
  always @(posedge clk) begin
    if (we) mem[wa] <= {ec, wd} ^ flip;
    else if (raw_s && s) mem[raw_a] <= {ec, dq};
    raw <= mem[re ? ra : scrub];  raw_a <= re ? ra : scrub;
    if (rst) begin raw_v <= 0; raw_s <= 0; scrub <= 0; rv <= 0; err1 <= 0; err2 <= 0; rd <= 0; fixed <= 0; end
    else begin
      raw_v <= re;  raw_s <= ~re;
      if (!re) scrub <= scrub + 1;
      rv <= raw_v;  rd <= dq;  err1 <= raw_v & s;  err2 <= raw_v & d;
      if (raw_s && s && !we) fixed <= fixed + 1;
    end
  end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [63:0] l;  reg [31:0] sum;  reg [15:0] n1, n2;  wire [63:0] rd;  wire rv, e1, e2;  wire [15:0] fixed;
  wire [71:0] flip = (l[5:0] == 0 ? 72'd1 << l[12:6] : 72'd0) ^ (l[9:0] == 64 ? 72'd1 << l[22:16] : 72'd0);
  ecc_ram u (.clk(clk), .rst(rst), .we(l[40]), .wa(l[31:23]), .wd({l[31:0], l[63:32]}), .flip(flip), .re(l[41]), .ra(l[50:42]), .rd(rd), .rv(rv), .err1(e1), .err2(e2), .fixed(fixed));
  always @(posedge clk)
    if (rst) begin l <= 64'hD1CE_0000_1357_2468; sum <= 0; n1 <= 0; n2 <= 0; end
    else begin
      l <= {l[62:0], 1'b0} ^ (l[63] ? 64'h42F0E1EBA9EA3693 : 64'd0);
      if (rv) sum <= {sum[30:0], sum[31]} ^ rd[63:32] ^ rd[31:0];
      if (e1) n1 <= n1 + 1;
      if (e2) n2 <= n2 + 1;
    end
  assign q = sum ^ {n1, n2} ^ {fixed, 16'd0};
endmodule
