// Named events passed round 64 rings of 4 threads, no time in between.
`ifndef N
`define N 100
`endif
module ring(input go, output reg [15:0] n);
  event e0, e1, e2, e3;
  initial n = 0;
  always @(posedge go) -> e0;
  always @(e0) begin n = n + 1; -> e1; end
  always @(e1) begin n = n ^ 3; -> e2; end
  always @(e2) begin n = n + 5; -> e3; end
  always @(e3) if (n[1:0] != 0) -> e0;
endmodule
module named;
  reg go; wire [1023:0] n; genvar g;
  generate for (g = 0; g < 64; g = g + 1) begin : r ring u(go, n[16*g +: 16]); end endgenerate
  initial begin go = 0; repeat (`N) begin #5 go = 1; #5 go = 0; end $display("%h", n[63:0]); end
endmodule
