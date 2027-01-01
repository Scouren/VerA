//@ args: --run
// A value change dump of registers that are written with a delay in the assignment (IEEE 1364-2005 9.2.2, 18.2): they change so long
// after the clock, also where the bench does nothing until long after that.
module dut(input clk, input rst, input [7:0] x, output reg [15:0] a, output reg [15:0] b, output [15:0] s);
  assign s = a ^ b;
  always @(posedge clk) if (rst) a <= #1 1; else a <= #1 {a[14:0], a[15]} + x;
  always @(posedge clk) if (rst) b <= #1 0; else b <= #1 b + s;
endmodule
module top;
  reg clk, rst; reg [7:0] x; wire [15:0] a, b, s; integer i, fd, lines; reg [8*100:1] text;
  dut u(clk, rst, x, a, b, s);
  initial begin
    $dumpfile("digital_dump_delayed.vcd"); $dumpvars(0, u);
    clk = 0; rst = 1; x = 3; repeat (3) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < 12; i = i + 1) begin #5 clk = 1; #5 clk = 0; x = x + 1; end
    $dumpoff; repeat (40) begin #5 clk = 1; #5 clk = 0; end
    $dumpon; repeat (4) begin #5 clk = 1; #5 clk = 0; end
    $dumpflush; fd = $fopen("digital_dump_delayed.vcd", "r"); lines = 0;
    while ($fgets(text, fd)) begin lines = lines + 1; if (lines > 2) $write("%0s", text); end
    $finish;
  end
endmodule
