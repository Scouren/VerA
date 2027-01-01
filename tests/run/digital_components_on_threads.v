//@ args: --run
// Six machines of six widths that know nothing of one another, and a clock that nobody disturbs: a program with
// VERA_DIG_THREADS=2 (the route "threads" of vera-test --exe-vs-run) runs them on two threads, with the same values.
// Each does most of its work seldom, so that it becomes a program of its own, not a lane.
module machine #(parameter S = 1, W = 24) (input clk, output [31:0] sum);
  reg [W-1:0] q, m[0:63], h[0:7];
  reg [2:0] state;
  reg [31:0] seldom;
  integer i;
  assign sum = q ^ seldom;
  initial begin
    q = S; state = 0; seldom = 0;
    for (i = 0; i < 64; i = i + 1) m[i] = S * i;
    for (i = 0; i < 8; i = i + 1) h[i] = i;
  end
  always @(posedge clk) begin
    q <= {q[W-2:0], q[W-1] ^ q[21] ^ q[1] ^ q[0]};
    if (q[6:0] == 5) case (state)
      0: begin m[q[12:7]] <= q * 3; state <= 1; end
      1: begin h[0] <= h[0] + m[q[12:7]]; h[1] <= h[1] ^ q; state <= 2; end
      2: begin h[2] <= h[1] * h[0] + q; h[3] <= h[3] + (q >> 3); state <= 3; end
      3: begin h[4] <= h[4] ^ (h[2] * h[3]); h[5] <= h[5] - m[q[10:5]]; state <= 4; end
      4: begin h[6] <= (h[4] + h[5]) * 7; h[7] <= h[7] ^ {h[6], 1'b1}; state <= 5; end
      5: begin for (i = 0; i < 8; i = i + 1) h[i] <= h[i] + m[i * 7] * i; state <= 6; end
      default: begin seldom <= seldom + h[q[9:7]] + h[q[4:2]]; state <= 0; end
    endcase
  end
endmodule
module top;
  reg clk = 0;
  wire [31:0] sum[0:5];
  integer k;
  genvar g;
  generate for (g = 0; g < 6; g = g + 1) begin : n machine #(g * 77 + 1, 24 + g) u(clk, sum[g]); end endgenerate
  initial begin
    repeat (20000) begin #5 clk = 1; #5 clk = 0; end
    for (k = 0; k < 6; k = k + 1) $display("%0d %h", k, sum[k]);
    $finish;
  end
endmodule
