//@ args: --run
// A value change dump while a loop of the bench runs a clocked design (IEEE 1364-2005 18.2), read back and printed: the loop writes an
// input, prints in every cycle, and looks at the design; variables of the loop are in the dump as they are at the end of
// each time step; $dumpoff and $dumpon between two loops; a size limit in the midst of the third (18.1.5).
module dut(input clk, input rst, input [7:0] d, output reg [15:0] sum, output [70:0] wide, output one);
  reg [70:0] w; reg [3:0] never;
  wire [15:0] next = sum + d;
  assign wide = ~w, one = ^sum;
  always @(posedge clk) if (rst) begin sum <= 0; w <= 5; end else begin sum <= next; w <= {w[62:0], w[70:63]} ^ d; end
endmodule
module top;
  reg clk, rst; reg [7:0] d; wire [15:0] sum; wire [70:0] wide; wire one; reg [8*100:1] text; integer fd, k, lines; reg [15:0] seen;
  dut u(clk, rst, d, sum, wide, one);
  initial begin
    $dumpfile("digital_dump_loop.vcd"); $dumpvars;
    clk = 0; rst = 1; d = 1; seen = 0; repeat (2) begin #5 clk = 1; #5 clk = 0; end #1 rst = 0;
    for (k = 0; k < 30; k = k + 1) begin
      #5 clk = 1; #5 clk = 0; d = d * 3 + 1; seen = seen ^ sum;
      if (k % 10 == 3) $display("%0d: %h %b %d", k, sum, one, seen);
    end
    $dumpoff;
    for (k = 0; k < 40; k = k + 1) begin #5 clk = 1; #5 clk = 0; d = d - 7; end
    $dumpon;
    for (k = 0; k < 20; k = k + 1) begin #5 clk = 1; #1 d = d + k; #4 clk = 0; end
    $dumplimit(9000);
    for (k = 0; k < 20; k = k + 1) begin #5 clk = 1; #5 clk = 0; d = ~d; end
    $dumpflush;
    fd = $fopen("digital_dump_loop.vcd", "r"); lines = 0;
    while ($fgets(text, fd)) begin lines = lines + 1; if (lines > 2) $write("%0s", text); end
    $display("%0d lines, %h %h", lines, sum, wide);
    $finish;
  end
endmodule
