// The least there is: 1,000 inverters with a delay, each with nets of its own, that all switch together.
`ifndef N
`define N 100
`endif
module cell1(input a, output y); assign #3 y = ~a; endmodule
module toggles;
  reg [999:0] a; integer n; genvar g;
  generate for (g = 0; g < 1000; g = g + 1) begin : c wire y; cell1 u(a[g], y); end endgenerate
  initial begin a = 0; for (n = 0; n < `N; n = n + 1) #10 a = ~a; $display("%b", c[7].y); end
endmodule
