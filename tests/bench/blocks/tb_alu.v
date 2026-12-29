`timescale 1ns/100ps
// a self-checking bench: directed vectors from $readmemh, then $random ones, a reference model in functions, tasks, a scoreboard with latency, coverage counters
module alu_pipe #(parameter W = 32) (input clk, input rst, input valid, input [3:0] op, input [W-1:0] a, input [W-1:0] b, output reg vout, output reg [W-1:0] y, output reg zero);
  reg v1, v2;  reg [3:0] o1, o2;  reg [W-1:0] a1, b1;  reg [W-1:0] r2;  reg [2*W-1:0] m2;
  wire [4:0] sh = b1[4:0];
  always @(posedge clk)
    if (rst) begin v1 <= 0; v2 <= 0; vout <= 0; y <= 0; zero <= 0; end
    else begin
      v1 <= valid; o1 <= op; a1 <= a; b1 <= b;
      v2 <= v1; o2 <= o1; m2 <= a1 * b1;
      case (o1)
        4'd0: r2 <= a1 + b1;  4'd1: r2 <= a1 - b1;  4'd2: r2 <= a1 & b1;  4'd3: r2 <= a1 | b1;  4'd4: r2 <= a1 ^ b1;
        4'd5: r2 <= a1 << sh; 4'd6: r2 <= a1 >> sh; 4'd7: r2 <= $signed(a1) >>> sh; 4'd8: r2 <= {{W-1{1'b0}}, $signed(a1) < $signed(b1)}; 4'd9: r2 <= {{W-1{1'b0}}, a1 < b1};
        default: r2 <= ~a1;
      endcase
      vout <= v2; y <= o2 == 4'd10 ? m2[W-1:0] : r2; zero <= (o2 == 4'd10 ? m2[W-1:0] : r2) == 0;
    end
endmodule
module top;
  reg clk, rst, valid;  reg [3:0] op;  reg [31:0] a, b;  wire vout, zero;  wire [31:0] y;
  alu_pipe dut (.clk(clk), .rst(rst), .valid(valid), .op(op), .a(a), .b(b), .vout(vout), .y(y), .zero(zero));
  reg [7:0] vectors [0:255];  reg [31:0] expected [0:15];  reg [3:0] wp, rp;  integer covered [0:15];
  integer n, i, errors, checked, seed;  reg [31:0] sum, l;
  always #5 clk = ~clk;
  function [31:0] model(input [3:0] o, input [31:0] p, input [31:0] r);
    case (o)
      4'd0: model = p + r;  4'd1: model = p - r;  4'd2: model = p & r;  4'd3: model = p | r;  4'd4: model = p ^ r;
      4'd5: model = p << r[4:0];  4'd6: model = p >> r[4:0];  4'd7: model = $signed(p) >>> r[4:0];
      4'd8: model = $signed(p) < $signed(r);  4'd9: model = p < r;  4'd10: model = p * r;  default: model = ~p;
    endcase
  endfunction
  task drive(input [3:0] o, input [31:0] p, input [31:0] r);
    begin
      @(negedge clk);
      valid = 1'b1; op = o; a = p; b = r;
      expected[wp] = model(o, p, r); wp = wp + 1;
      covered[o] = covered[o] + 1;
    end
  endtask
  task idle; begin @(negedge clk); valid = 1'b0; end endtask
  always @(negedge clk)
    if (vout) begin
      if (y !== expected[rp]) begin errors = errors + 1; $display("%t: got %h, expected %h", $time, y, expected[rp]); end
      if (zero !== (expected[rp] == 0)) errors = errors + 1;
      rp = rp + 1; checked = checked + 1; sum = {sum[30:0], sum[31]} ^ y;
    end
  initial begin
    if (!$value$plusargs("n=%d", n)) n = 1000;
    $readmemh("vec.hex", vectors);
    clk = 0; rst = 1; valid = 0; op = 0; a = 0; b = 0; wp = 0; rp = 0; errors = 0; checked = 0; sum = 0; seed = 7; l = 1;
    for (i = 0; i < 16; i = i + 1) covered[i] = 0;
    repeat (3) @(negedge clk);
    rst = 0;
    for (i = 0; i < 64; i = i + 1) drive(vectors[i][3:0], {4{vectors[i+1]}}, {24'd0, vectors[i+2]});
    for (i = 0; i < n - 70; i = i + 1) begin
      l = l * 32'd1664525 + 32'd1013904223;
      if (l[31:29] == 0) idle; else drive(l[28:25] % 11, l, {l[15:0], l[31:16]});
    end
    repeat (6) idle;
    for (i = 0; i < 11; i = i + 1) if (covered[i] == 0) $display("operation %0d never came up", i);
    $display("%0d checked, %0d errors", checked, errors);
    $display("%h", sum); $finish;
  end
endmodule
