// CORDIC: sixteen pipelined rotation stages by generate, signed arithmetic; a phase accumulator before it and a CIC decimator behind
module cordic_stage #(parameter W = 18, parameter I = 0, parameter [31:0] ATAN = 0) (
  input clk, input signed [W-1:0] xi, input signed [W-1:0] yi, input signed [31:0] zi, output reg signed [W-1:0] xo, output reg signed [W-1:0] yo, output reg signed [31:0] zo);
  wire neg = zi[31];
  always @(posedge clk) begin
    xo <= neg ? xi + (yi >>> I) : xi - (yi >>> I);
    yo <= neg ? yi - (xi >>> I) : yi + (xi >>> I);
    zo <= neg ? zi + ATAN : zi - ATAN;
  end
endmodule

module cordic #(parameter W = 18, parameter N = 16) (input clk, input [31:0] phase, output signed [W-1:0] c, output signed [W-1:0] s);
  function [31:0] atan(input integer i);
    case (i)
      0: atan = 32'h20000000;  1: atan = 32'h12E4051E;  2: atan = 32'h09FB385B;  3: atan = 32'h051111D4;
      4: atan = 32'h028B0D43;  5: atan = 32'h0145D7E1;  6: atan = 32'h00A2F61E;  7: atan = 32'h00517C55;
      8: atan = 32'h0028BE53;  9: atan = 32'h00145F2F; 10: atan = 32'h000A2F98; 11: atan = 32'h000517CC;
      12: atan = 32'h00028BE6; 13: atan = 32'h000145F3; 14: atan = 32'h0000A2FA; default: atan = 32'h0000517D;
    endcase
  endfunction
  localparam signed [W-1:0] K = 18'sd79594;
  wire signed [W-1:0] x [0:N], y [0:N];  wire signed [31:0] z [0:N];
  reg signed [W-1:0] x0, y0;  reg signed [31:0] z0;
  always @(posedge clk)                          // into the right half plane
    case (phase[31:30])
      2'b00, 2'b11: begin x0 <= K; y0 <= 0; z0 <= phase; end
      2'b01: begin x0 <= 0; y0 <= K; z0 <= {2'b00, phase[29:0]}; end
      2'b10: begin x0 <= 0; y0 <= -K; z0 <= {2'b11, phase[29:0]}; end
    endcase
  assign x[0] = x0, y[0] = y0, z[0] = z0;
  genvar i;
  generate for (i = 0; i < N; i = i + 1) begin : st
    cordic_stage #(.W(W), .I(i), .ATAN(atan(i))) u (.clk(clk), .xi(x[i]), .yi(y[i]), .zi(z[i]), .xo(x[i+1]), .yo(y[i+1]), .zo(z[i+1]));
  end endgenerate
  assign c = x[N], s = y[N];
endmodule

module cic #(parameter W = 18, parameter R = 8, parameter ST = 3) (input clk, input rst, input signed [W-1:0] d, output reg signed [W+8:0] q, output reg v);
  reg signed [W+8:0] acc [0:ST-1], dly [0:ST-1];  reg [3:0] c;  integer k;  reg signed [W+8:0] t;
  always @(posedge clk)
    if (rst) begin c <= 0; v <= 0; q <= 0; for (k = 0; k < ST; k = k + 1) begin acc[k] <= 0; dly[k] <= 0; end end
    else begin
      acc[0] <= acc[0] + d;
      for (k = 1; k < ST; k = k + 1) acc[k] <= acc[k] + acc[k-1];
      v <= 1'b0;
      c <= c == R - 1 ? 4'd0 : c + 4'd1;
      if (c == R - 1) begin
        t = acc[ST-1];
        for (k = 0; k < ST; k = k + 1) begin dly[k] <= t; t = t - dly[k]; end
        q <= t; v <= 1'b1;
      end
    end
endmodule

module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [31:0] phase, step, sum;  wire signed [17:0] c, s;  wire signed [26:0] fc, fs;  wire vc, vs;
  cordic u_c (.clk(clk), .phase(phase), .c(c), .s(s));
  reg [4:0] warm;  always @(posedge clk) if (rst) warm <= 0; else if (!warm[4] || !warm[2]) warm <= warm + 1;   // the pipeline fills
  wire hold = !(warm[4] & warm[2]);
  cic u_i (.clk(clk), .rst(hold), .d(c), .q(fc), .v(vc));
  cic u_q (.clk(clk), .rst(hold), .d(s), .q(fs), .v(vs));
  always @(posedge clk)
    if (rst) begin phase <= 0; step <= 32'd12345678; sum <= 0; end
    else begin phase <= phase + step; if (&phase[7:0]) step <= step + 32'd98765; if (vc) sum <= {sum[28:0], sum[31:29]} ^ {5'd0, fc} ^ {fs, 5'd0}; end
  assign q = sum;
endmodule
