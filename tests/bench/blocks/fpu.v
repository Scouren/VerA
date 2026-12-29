// single-precision adder (four stages) and multiplier (three stages), rounding to nearest even, no subnormals
module lzc28 (input [27:0] x, output reg [4:0] n);
  integer i;
  always @* begin
    n = 5'd28;
    for (i = 0; i < 28; i = i + 1) if (x[i]) n = 27 - i;
  end
endmodule

module fp_add (input clk, input rst, input in_valid, input [31:0] a, input [31:0] b, input sub, output reg out_valid, output reg [31:0] y);
  // 1: swap so that |x| >= |y|
  reg v1, sx1, sy1;  reg [7:0] ex1, d1;  reg [23:0] mx1, my1;  reg nan1, inf1;
  wire sb = b[31] ^ sub;
  wire big = a[30:0] >= b[30:0];
  wire a_nan = &a[30:23] & |a[22:0], b_nan = &b[30:23] & |b[22:0], a_inf = &a[30:23] & ~|a[22:0], b_inf = &b[30:23] & ~|b[22:0];
  always @(posedge clk) begin
    v1 <= in_valid & ~rst;
    sx1 <= big ? a[31] : sb;  sy1 <= big ? sb : a[31];
    ex1 <= big ? a[30:23] : b[30:23];
    d1  <= big ? a[30:23] - b[30:23] : b[30:23] - a[30:23];
    mx1 <= big ? {|a[30:23], a[22:0]} : {|b[30:23], b[22:0]};
    my1 <= big ? {|b[30:23], b[22:0]} : {|a[30:23], a[22:0]};
    nan1 <= a_nan | b_nan | (a_inf & b_inf & (a[31] != sb));  inf1 <= a_inf | b_inf;
  end
  // 2: align with a sticky bit, add
  wire [50:0] wide = {my1, 27'd0} >> d1;
  wire [26:0] aligned = d1 > 26 ? {26'd0, |my1} : {wide[50:25], |wide[24:0]};
  reg v2, s2, nan2, inf2;  reg [7:0] e2;  reg [27:0] m2;
  always @(posedge clk) begin
    v2 <= v1 & ~rst;  s2 <= sx1;  e2 <= ex1;  nan2 <= nan1;  inf2 <= inf1;
    m2 <= sx1 == sy1 ? {1'b0, mx1, 3'b000} + {1'b0, aligned} : {1'b0, mx1, 3'b000} - {1'b0, aligned};
  end
  // 3: normalise
  wire [4:0] n2;  lzc28 u_lzc (.x(m2), .n(n2));
  reg v3, s3, nan3, inf3, z3;  reg signed [9:0] e3;  reg [27:0] m3;
  always @(posedge clk) begin
    v3 <= v2 & ~rst;  s3 <= s2;  nan3 <= nan2;  inf3 <= inf2;  z3 <= m2 == 0;
    m3 <= m2 << n2;  e3 <= $signed({2'b00, e2}) + 10'sd1 - $signed({5'b0, n2});
  end
  // 4: round, pack
  wire up = m3[3] & (m3[4] | |m3[2:0]);
  wire [24:0] r = {1'b0, m3[27:4]} + {24'd0, up};
  wire signed [9:0] e4 = e3 + (r[24] ? 10'sd1 : 10'sd0);
  always @(posedge clk) begin
    out_valid <= v3 & ~rst;
    if (nan3) y <= 32'h7FC0_0000;
    else if (inf3 || e4 >= 255) y <= {s3, 8'hFF, 23'd0};
    else if (z3 || e4 <= 0) y <= {s3 & ~z3, 31'd0};
    else y <= {s3, e4[7:0], r[24] ? r[23:1] : r[22:0]};
  end
endmodule

module fp_mul (input clk, input rst, input in_valid, input [31:0] a, input [31:0] b, output reg out_valid, output reg [31:0] y);
  reg v1, s1, z1, n1, i1;  reg signed [9:0] e1;  reg [47:0] p1;
  always @(posedge clk) begin
    v1 <= in_valid & ~rst;  s1 <= a[31] ^ b[31];
    p1 <= {1'b1, a[22:0]} * {1'b1, b[22:0]};
    e1 <= $signed({2'b0, a[30:23]}) + $signed({2'b0, b[30:23]}) - 10'sd127;
    z1 <= ~|a[30:23] | ~|b[30:23];  i1 <= &a[30:23] | &b[30:23];
    n1 <= (&a[30:23] & |a[22:0]) | (&b[30:23] & |b[22:0]) | (&a[30:23] & ~|b[30:23]) | (&b[30:23] & ~|a[30:23]);
  end
  reg v2, s2, z2, n2, i2, g2, t2;  reg signed [9:0] e2;  reg [23:0] m2;
  always @(posedge clk) begin
    v2 <= v1 & ~rst;  s2 <= s1;  z2 <= z1;  n2 <= n1;  i2 <= i1;
    if (p1[47]) begin m2 <= p1[47:24]; g2 <= p1[23]; t2 <= |p1[22:0]; e2 <= e1 + 10'sd1; end
    else        begin m2 <= p1[46:23]; g2 <= p1[22]; t2 <= |p1[21:0]; e2 <= e1; end
  end
  wire [24:0] r = m2 + (g2 & (t2 | m2[0]));
  wire signed [9:0] e3 = e2 + $signed({9'd0, r[24]});
  always @(posedge clk) begin
    out_valid <= v2 & ~rst;
    casez ({n2, i2 | (e3 >= 255), z2 | (e3 <= 0)})
      3'b1??: y <= 32'h7FC00000;
      3'b01?: y <= {s2, 8'hFF, 23'h0};
      3'b001: y <= {s2, 31'h0};
      default: y <= {s2, e3[7:0], r[24] ? 23'h0 : r[22:0]};
    endcase
  end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] l, sum;  wire va, vm;  wire [31:0] ya, ym;
  // operands near one another, so that additions cancel now and then
  wire [31:0] a = {l[31], 4'b0111, l[2:0], l[26:4]}, b = {l[5], 4'b0111, l[10:8], l[30:8]};
  fp_mul u_mul (.clk(clk), .rst(rst), .in_valid(l[3:0] != 0), .a(a), .b(b), .out_valid(vm), .y(ym));
  fp_add u_add (.clk(clk), .rst(rst), .in_valid(vm), .a(ym), .b(b), .sub(l[7]), .out_valid(va), .y(ya));
  always @(posedge clk)
    if (rst) begin l <= 32'd77; sum <= 0; end
    else begin l <= l * 32'd1664525 + 32'd1013904223; if (va) sum <= {sum[30:0], sum[31]} ^ ya; end
  assign q = sum;
endmodule
