//@ check: vpi
//@ run: callbacks.c
// Callbacks (IEEE 1364-2005 27.33): the simulator actions in order, the time callbacks
// and their regions, value changes in every format, removal, vpi_get_cb_info, and what
// a startup routine may and may not do (26.2.4).
`timescale 1ns/1ps
module callbacks;
  reg [3:0] r;
  wire [3:0] w;
  reg s;
  real x;
  assign w = ~r;
  initial begin
    r = 4'd1;
    s = 0;
    x = 0.5;
    #5 r = 4'd2;
    s = 1;
    #5 r <= 4'd3;
    x = 1.5;
    #5 $display("display at %0t", $time);
  end
endmodule
