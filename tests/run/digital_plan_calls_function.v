//@ args: --run
// A function with constant arguments is an index of a target (IEEE 1364-2005 10.4.5): it is called while the schedule is
// made, before anything has readers.
module dut(input clk, input rst, input [7:0] d, output reg [7:0] p);
  function [2:0] at(input [2:0] n);
    reg [2:0] t;
    begin t = n; t = t ^ 3; at = t; end
  endfunction
  always @(posedge clk) begin p[at(3'd2)] <= d[0]; p[7:4] <= d[7:4]; end
  always @(posedge rst) begin p[0] <= 1; p[2] <= d[1]; end
endmodule
module top;
  reg clk, rst; reg [7:0] d; wire [7:0] p;
  dut u(clk, rst, d, p);
  initial begin
    clk = 0; rst = 0; d = 8'h95;
    #1 clk = 1; #1 rst = 1; #1 $display("%b", p);
  end
endmodule
