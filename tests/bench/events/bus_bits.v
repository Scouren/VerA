// 1,000 cells drive one bit each of one net, and 1,000 others read one bit each of it.
`ifndef N
`define N 100
`endif
module drv(input a, output y); assign #3 y = ~a; endmodule
module bus_bits;
  reg [999:0] a; wire [999:0] y; wire [999:0] z; integer n; genvar g;
  generate for (g = 0; g < 1000; g = g + 1) begin : c
    drv u(a[g], y[g]);
    assign #2 z[g] = y[g] ^ y[(g + 7) % 1000];
  end endgenerate
  initial begin
    a = 1;
    for (n = 0; n < `N; n = n + 1) #10 a = {a[998:0], a[999] ^ a[7] ^ a[3] ^ a[1]} ^ (a << 13);
    #10 $display("%h", z);
  end
endmodule
