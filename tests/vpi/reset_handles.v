//@ check: vpi
//@ run: reset_handles.c
//@ args: --std=1364-2005
// vpi_control(vpiReset): handles of the design stand for the same after it; what the application had made for itself
// in the run that ended (an expression only it looked at) is no more, and is refused.
module top;
  reg [3:0] a, b;
  wire [3:0] y;
  assign y = a & b;
  initial begin
    a = 1; b = 3;
    #1 a = b + 2;
    #1 b = a - $random;
    #1 $again;
  end
endmodule
