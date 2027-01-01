// The library module of tests/vpi/files.v.
module inverter #(parameter W = 1) (output [W-1:0] y, input [W-1:0] a);
  assign y = ~a;
endmodule
