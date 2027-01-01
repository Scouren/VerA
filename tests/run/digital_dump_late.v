//@ args: --run
// A value change dump that begins after a long run without one, stops, and goes on (IEEE 1364-2005 18.1.4, 18.2), read back and printed:
// at every section all variables have the values of that moment, those of the function too; between $dumpoff and $dumpon the design runs on.
module dut(input clk, input rst, output reg [7:0] n, output [7:0] m, output reg p);
  function [7:0] mix(input [7:0] a); mix = a ^ {a[3:0], 4'h5}; endfunction
  assign m = mix(n);
  always @(posedge clk) if (rst) n <= 0; else n <= #1 m + 3;
  always @* p = ^m;
endmodule
module top;
  reg clk, rst; wire [7:0] n, m; wire p; reg [8*100:1] text; integer i, fd, k;
  dut u(clk, rst, n, m, p);
  initial begin
    clk = 0; rst = 1; repeat (2) begin #5 clk = 1; #5 clk = 0; end #1 rst = 0;
    for (i = 0; i < 100; i = i + 1) begin #5 clk = 1; #5 clk = 0; end
    $display("%h %h %b", n, m, p);
    $dumpfile("digital_dump_late.vcd"); $dumpvars(0, u);
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 $dumpoff;
    repeat (100) begin #5 clk = 1; #5 clk = 0; end
    #1 $dumpon;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    #1 $dumpoff; $dumpflush;
    fd = $fopen("digital_dump_late.vcd", "r"); k = 0;
    while ($fgets(text, fd)) begin k = k + 1; if (k > 2) $write("%0s", text); end
    $display("%h %h %b", n, m, p);
    $finish;
  end
endmodule
