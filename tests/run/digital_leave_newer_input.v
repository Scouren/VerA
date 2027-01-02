//@ args: --run
// The bench writes `d` on both sides of a clock edge within one time step, and a block on that edge reads `d` and logic behind it (w1). The block
// runs before the logic hears of the second write: it sees the new `d` and the net of the one before, also in the step in which the component
// has to leave its kernel, since the block on the other edge has read the first `d`. (tools/digital_fuzz.py --kind designs, seed 20424, reduced.)
module cell_t(input clk, input rst, input en, input [7:0] d, input [15:0] seed, output [31:0] q);
  reg signed [0:19] r0;
  reg [19:0] r1;
  reg [1:0] r2;
  reg [4:0] r3;
  reg signed [1:0] r4;
  reg [0:1] r5;
  wire [7:0] w0;
  wire [3:0] w1;
  wire [31:0] w2;
  assign w1 = (d ^ r1);
  always @(negedge clk) begin
      if (rst) begin
      end else begin
      if (((-d[7]) ? (seed ~^ 3'h0) : (3'h1 === r2))) begin
      casex (seed[3:0])
      4'b0111: begin
      r1[3] <= (32'h99bd52da >= r3);
      end
      4'b0111: begin
      end
      endcase
      end
      else begin
      if ((r3 + (8'hf2 + r4[r5]))) begin
      end
      casex (w0[3:0])
      4'b001?: begin
      end
      endcase
      end
      casex (r0[0:3])
      4'b?101: begin
      casex (r4)
      2'b00: begin
      end
      endcase
      end
      default: begin
      if ({(r2)}) begin
      end
      end
      endcase
      end
  end
  always @(posedge clk) begin
      if (rst) begin
      r3 <= 5'h1f;
      end else begin
      if (({(r1)} + (r5 > d[3]))) begin
      casez (en)
      1'b0: begin
      end
      default: begin
      r0 <= ((-r3) & (seed ? 1'h1 : 3'h4));
      r0 <= (((w1 & 16'hb39d) + (r3 ^ 32'hd3574e8c)) * ({(r3)} ^ (r2[5] == r0[8])));
      end
      endcase
      if (((r2 <<< en) ^ (1'h0 / d))) begin
      r3 <= (^rst);
      r0 <= (-(en ? w2 : 1'h1));
      end
      end
      if ($unsigned((8'h2f >> r3))) begin
      r4 <= ((w1 / r1) + (w0[3] << 0));
      r4 <= ((w0 ? 1'h0 : 16'h983) == r1[en]);
      end
      else begin
      casex (w1)
      4'b0011: begin
      r5 <= (1'h1 && {2{w2}});
      r5 <= ((r3 ? r1 : d) ? (32'h1 + d) : (r2 % en));
      end
      endcase
      r5[r4] <= (~(w2 >> (r2 >> rst)));
      end
      end
  end
  assign q = (r0) ^ (r1) ^ (r2) ^ (r3) ^ (r4) ^ (r5) ^ (w0) ^ (w1) ^ (w2);
endmodule
module top;
  parameter N = 2;
  reg clk, rst, en;
  reg [7:0] d;
  reg [31:0] s;
  wire [31:0] q [0:N-1];
  genvar g;
  generate for (g = 0; g < N; g = g + 1) begin : u
    cell_t c(.clk(clk), .rst(rst), .en(en), .d(d), .seed(16'h1357 + g * 291), .q(q[g]));
  end endgenerate
  integer k, i, sel; reg [31:0] sum, cnt;
  wire [31:0] qs = q[sel];
  task draw; begin s = {s[30:0], s[31] ^ s[21] ^ s[1] ^ s[0]}; d = s[7:0]; end endtask
  initial begin
    clk = 0; s = 32'hc539389d; cnt = 0; rst = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (i = 0; i < 60; i = i + 1) begin sel = (sel + 1) % 2; #1 clk = 1;   #5 clk = 0;  end
    i = 0; while (i < 65 && cnt < 107) begin if (i == 58) $display("%0t %h %h", $time, sum, qs); #5 clk = 1; #1 if (i == 58) $display("%0t %h %h", $time, sum, qs); #3 clk = 0;  i = i + 1; end
    i = 0; repeat (73) begin draw; #0 clk = 1; draw;   #5 clk = 0; end
  end
endmodule
module look_; initial begin #996; repeat (60) begin #5 $display("%0t d %h r5 %b %b w1 %b q %h", $time, top.d, top.u[0].c.r5, top.u[1].c.r5, top.u[0].c.w1, top.q[0]); end $finish(0); end endmodule
