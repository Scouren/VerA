//@ args: --run
// A value change dump and a force that are in the text and not carried out: the run is that of a design without them. With the
// plusarg `vcd` the dump shows the variables of the function and of the task too (IEEE 1364-2005 18.1.2).
module dut(input clk, input rst, input [7:0] d, output reg [15:0] n, output [7:0] m);
  function [7:0] mix(input [7:0] a); reg [7:0] t; begin t = a ^ {a[3:0], 4'h5}; mix = t + 1; end endfunction
  task add(input [7:0] a); reg [7:0] twice; begin twice = a << 1; n <= n + twice; end endtask
  assign m = d[0] ? mix(n[7:0]) : 8'h3c;
  always @(posedge clk) if (rst) n <= 0; else if (d[1]) add(m); else n <= {n[14:0], n[15]} + 7;
endmodule
module top;
  reg clk, rst; reg [7:0] d; wire [15:0] n; wire [7:0] m; integer i;
  dut u(clk, rst, d, n, m);
  initial begin
    if ($test$plusargs("vcd")) begin $dumpfile("digital_dump_not_asked.vcd"); $dumpvars; end
    if ($test$plusargs("bad")) force u.n = 0;
    clk = 0; rst = 1; d = 1;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    #1 rst = 0;
    for (i = 0; i < 200; i = i + 1) begin #5 clk = 1; #5 clk = 0; if (i % 40 == 7) begin d = d + 1; $display("%0t %h %h", $time, n, m); end end
    #1 $display("%0t %h %h", $time, n, m);
    $finish;
  end
endmodule
