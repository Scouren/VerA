// Nets of 1,000 bits that are delayed as a whole, one behind the other.
`ifndef N
`define N 100
`endif
module wide_net;
  reg [999:0] a; wire [999:0] w [0:8]; genvar g; integer n;
  assign w[0] = a;
  generate for (g = 0; g < 8; g = g + 1) begin : s assign #1 w[g + 1] = ~w[g] ^ (w[g] << 1); end endgenerate
  initial begin
    a = 1;
    for (n = 0; n < `N; n = n + 1) #10 a = {a[998:0], a[999] ^ a[7]} ^ (a << 17);
    #10 $display("%h", w[8]);
  end
endmodule
