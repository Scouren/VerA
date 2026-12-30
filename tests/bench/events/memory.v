// 32 memories read and written with delays through nets.
`ifndef N
`define N 100
`endif
module ram(input ck, we, input [5:0] a, input [31:0] d, output [31:0] q);
  reg [31:0] m [0:63]; reg [5:0] ra; integer i;
  initial for (i = 0; i < 64; i = i + 1) m[i] = i;
  always @(posedge ck) begin if (we) m[a] <= #1 d; ra <= #1 a; end
  assign #2 q = m[ra];
endmodule
module memory;
  reg ck, we; reg [5:0] a; reg [31:0] d; wire [31:0] q [0:31]; genvar g; integer n;
  generate for (g = 0; g < 32; g = g + 1) begin : r ram u(ck, we, a ^ g[5:0], d + g, q[g]); end endgenerate
  initial begin
    ck = 0; we = 0; a = 0; d = 1;
    for (n = 0; n < `N; n = n + 1) begin #5 ck = 1; #5 ck = 0; we = n[0]; a = a * 5 + 1; d = d * 7 + q[n % 32]; end
    $display("%h %h", q[0], q[31]);
  end
endmodule
