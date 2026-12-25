//@ args: --run
// `q <= #1 d` where nothing happens before the update, and then something does: the bench looks and writes an input within that time.
module dut(input clk, input rst, input [7:0] x, output reg [15:0] a, output reg [15:0] b, output [15:0] s);
  assign s = a ^ b;
  always @(posedge clk) if (rst) a <= #1 1; else a <= #1 {a[14:0], a[15]} + x;
  always @(posedge clk) if (rst) b <= #1 0; else b <= #1 b + s;
endmodule
module top;
  reg clk, rst; reg [7:0] x; wire [15:0] a, b, s; integer i;
  dut u(clk, rst, x, a, b, s);
  initial begin
    clk = 0; rst = 1; x = 3; repeat (3) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < 60; i = i + 1) begin #5 clk = 1; #5 clk = 0; end $display("%0t %h %h %h", $time, a, b, s);
    for (i = 0; i < 6; i = i + 1) begin #5 clk = 1; $write("%h ", a); #1 $write("%h ", a); x = x + 5; $write("%h ", s); #1 $display("%h %h", a, s); #3 clk = 0; end
    for (i = 0; i < 60; i = i + 1) begin #5 clk = 1; #1 x = x + 1; #4 clk = 0; end $display("%0t %h %h %h", $time, a, b, s);
    for (i = 0; i < 60; i = i + 1) begin #1 clk = 1; #1 clk = 0; end $display("%0t %h %h %h", $time, a, b, s);
    #1 $display("%0t %h %h %h", $time, a, b, s);
    #5 clk = 1; #1 u.a = 16'h77; $display("%h", a); #1 $display("%h", a); #3 clk = 0;            // a write of its own time
    for (i = 0; i < 60; i = i + 1) begin #5 clk = 1; #5 clk = 0; end $display("%0t %h %h %h", $time, a, b, s);
    #5 clk = 1; $finish;
  end
endmodule
