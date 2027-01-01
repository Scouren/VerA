//@ args: --run
// Words built bit by bit in loops, which the kernels compute as words (src/backend/bits.cpp, bit_tables.cpp): each beside the same thing said
// another way, `bad` counts where they part. A second copy has a register that is never given a value, so its kernel keeps to four states.
module words
    #(parameter KNOWN = 1)
    (input clk,
     input rst,
     output reg [31 : 0] sum,
     output reg [15 : 0] bad);
  reg [63 : 0] s;
  wire [63 : 0] s1 = s ^ (s << 13), s2 = s1 ^ (s1 >> 7), sn = s2 ^ (s2 << 17);
  reg [31 : 0] never;
  integer i;
  // a decoder, a thermometer, comparisons with other constants, a guard, an inverted bit
  reg [31 : 0] hot, we;
  reg [63 : 0] therm, fixed;
  reg [15 : 0] hit;
  always @* begin
    for (i = 0; i < 32; i = i + 1) hot[i] = s[4 : 0] == i;
    for (i = 0; i < 64; i = i + 1) therm[i] = s[13 : 8] > i;
    for (i = 0; i < 16; i = i + 1) hit[i] = s[33 : 26] == i * 17 + 3;
    we = 0;
    for (i = 0; i < 32; i = i + 1)
      if (s[20] && s[25 : 21] == i) we[i] = 1'b1;
    fixed = s;
    for (i = 0; i < 64; i = i + 1)
      if (s[40] && s[47 : 41] == i + 5) fixed[i] = ~s[i];
  end
  wire [63 : 0] fixed2 = s ^ (s[40] && s[47 : 41] >= 5 && s[47 : 41] < 69 ? 64'd1 << (s[47 : 41] - 5) : 64'd0);
  // the last and the first bit that is set
  reg [5 : 0] top, low;
  reg found;
  always @* begin
    top = 0;
    for (i = 0; i < 32; i = i + 1)
      if (s[i + 16]) top = i + 1;
    low = 32;
    found = 0;
    for (i = 0; i < 32; i = i + 1)
      if (!found && s[i + 16]) begin
        low = i;
        found = 1;
      end
  end
  // a scrambler whose taps come out of the word itself, a CRC, a parity
  reg [57 : 0] t;
  reg [63 : 0] o;
  reg [31 : 0] crc;
  reg [6 : 0] par;
  always @* begin
    t = s[57 : 0];
    for (i = 0; i < 64; i = i + 1) begin
      o[i] = sn[i] ^ t[38] ^ t[57];
      t = {t[56 : 0], o[i]};
    end
    crc = s[31 : 0];
    for (i = 0; i < 8; i = i + 1) crc = crc[0] ? (crc >> 1) ^ 32'hEDB88320 : crc >> 1;
    par = 0;
    for (i = 0; i < 64; i = i + 1)
      if (i & 5) par[i % 7] = par[i % 7] ^ s[i];
  end
  wire
      [121 : 0]
          whole =
              {
                  o,     s[0],  s[1],  s[2],  s[3],  s[4],  s[5],  s[6],  s[7],  s[8],  s[9],  s[10],
                  s[11], s[12], s[13], s[14], s[15], s[16], s[17], s[18], s[19], s[20], s[21], s[22],
                  s[23], s[24], s[25], s[26], s[27], s[28], s[29], s[30], s[31], s[32], s[33], s[34],
                  s[35], s[36], s[37], s[38], s[39], s[40], s[41], s[42], s[43], s[44], s[45], s[46],
                  s[47], s[48], s[49], s[50], s[51], s[52], s[53], s[54], s[55], s[56], s[57]};  // what went in, the oldest first
  wire [63 : 0] o2 = sn ^ whole[19 +: 64] ^ whole[0 +: 64];
  // an arbiter that goes round
  reg [2 : 0] last, j;
  reg [4 : 0] grant;
  reg f;
  always @* begin
    grant = 0;
    f = 0;
    j = last;
    for (i = 0; i < 5; i = i + 1) begin
      j = j == 4 ? 0 : j + 1;
      if (!f && s[j + 50]) begin
        grant[j] = 1;
        f = 1;
      end
    end
  end
  // clog2 as a loop that shifts until nothing is left
  function integer clog2
      (input [40 : 0] v);
    begin
      v = v - 1;
      for (clog2 = 0; v != 0; clog2 = clog2 + 1) v = v >> 1;
    end
  endfunction
  wire [5 : 0] size = clog2((s[40 : 0] >> s[45 : 41]) | 1);
  always @(posedge clk)
    if (rst) begin
      s <= 64'h0123456789abcdef;
      sum <= 0;
      bad <= 0;
      last <= 0;
      if (KNOWN) never <= 0;
    end else begin
      s <= sn;
      never <= {never[30 : 0], never[31]};
      if (grant != 0) last <= grant[1] ? 1 : grant[2] ? 2 : grant[3] ? 3 : grant[4] ? 4 : 0;
      sum <= {sum[30 : 0], sum[31]} ^ hot ^ therm[31 : 0] ^ therm[63 : 32] ^ { hit, grant, size } ^ we ^ crc ^
      { top, low, found, par } ^ fixed[63 : 32] ^ o[31 : 0] ^ o[63 : 32];
      bad <= bad + (hot !== 32'd1 << s[4 : 0]) + (therm !== (64'd1 << s[13 : 8]) - 64'd1) +
             (we !== (s[20] ? 32'd1 << s[25 : 21] : 32'd0)) + (fixed !== fixed2) + (o !== o2) +
             (s[47 : 16] != 0 && (top == 0 || !s[top + 15] || (s[47 : 16] >> top) != 0)) +
             (s[47 : 16] != 0 && (!s[low + 16] || (s[47 : 16] & ((32'd1 << low) - 1)) != 0));
    end
endmodule
module top;
  reg clk = 0, rst = 1;
  wire [31 : 0] a, b;
  wire [15 : 0] x, y;
  integer n;
  words #(1)
      known(clk,
            rst,
            a,
            x);
  words #(0)
      partly(clk,
             rst,
             b,
             y);
  initial begin
    repeat (2) begin
      #5 clk = 1;
      #5 clk = 0;
    end
    rst = 0;
    for (n = 0; n < 2000; n = n + 1) begin
      #5 clk = 1;
      #5 clk = 0;
      if (n % 400 == 399) $display("%0d: %h %0d, %h %0d", n + 1, a, x, b, y);
    end
    $finish;
  end
endmodule
