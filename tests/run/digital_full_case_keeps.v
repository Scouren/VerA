//@ args: --run
// A `case` that names every value and has no default keeps its value while the selector has unknown bits. A kernel
// has to know what that was, and what reads it from outside too.
module sub(input [3:0] a, output reg [7:0] y, output reg [1:0] z);
  always @* case (a)
    0: begin y = 8'h63; z = 1; end 1: begin y = 8'h7c; z = 2; end 2: begin y = 8'h77; z = 0; end 3: begin y = 8'h7b; z = 3; end
    4: begin y = 8'hf2; z = 1; end 5: begin y = 8'h6b; z = 1; end 6: begin y = 8'h6f; z = 2; end 7: begin y = 8'hc5; z = 2; end
    8: begin y = 8'h30; z = 0; end 9: begin y = 8'h01; z = 3; end 10: begin y = 8'h67; z = 1; end 11: begin y = 8'h2b; z = 0; end
    12: begin y = 8'hfe; z = 3; end 13: begin y = 8'hd7; z = 1; end 14: begin y = 8'hab; z = 2; end 15: begin y = 8'h76; z = 0; end
  endcase
endmodule
module only(input [2:0] a, output reg [7:0] y);
  always @* case (a) 0: y = 8'h11; 1: y = 8'h22; 2: y = 8'h44; 3: y = 8'h88; 4: y = 8'hee; 5: y = 8'hdd; 6: y = 8'hbb; 7: y = 8'h77; endcase
endmodule
module dut(input clk, input rst, input [3:0] d, output reg [15:0] q, output [7:0] y, y2, output [1:0] z);
  reg [3:0] s; reg [2:0] c; reg [3:0] m [0:15]; reg [7:0] n;
  sub u(.a(s ^ {1'b0, c}), .y(y), .z(z));
  only v(.a(s[3:1]), .y(y2));
  always @(posedge clk) if (rst) begin s <= 1; c <= 0; q <= 0; n <= 0; end
    else begin
      n <= n + 1; c <= c + 3;
      s <= n[4:0] == 9 ? 4'bx : n[4:0] == 17 ? {2'b01, 1'bz, 1'b0} : n[5:0] == 41 ? m[n[3:0]] : n[4:0] == 18 ? d : s * 5 + z;
      if (n[0]) m[y[3:0]] <= y[7:4];
      q <= {q[14:0], q[15]} ^ y ^ {y2, 8'd0} ^ z;
    end
endmodule
module top;
  reg clk, rst; reg [3:0] d; wire [15:0] q; wire [7:0] y, y2; wire [1:0] z; integer i;
  dut u(clk, rst, d, q, y, y2, z);
  initial begin
    clk = 0; rst = 1; d = 3; repeat (2) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < 80; i = i + 1) begin d = d + 7; #5 clk = 1; #5 clk = 0; $display("%0d %h %h %h %h %b", i, q, y, y2, z, u.s); end
    repeat (200) begin #5 clk = 1; #5 clk = 0; end
    $display("%h %h %h %h", q, y, y2, z);
    $finish;
  end
endmodule
