//@ args: --emit=rtlil
// cosim: clean
// Generate constructs: names of blocks become part of the names of wires and cells.
module cell1(input a, b, output y);
  assign y = a & ~b;
endmodule
module generated #(parameter N = 4, MODE = 1) (input clk, input [N-1:0] a, b, output [N-1:0] y, output [N-1:0] sum, output reg [N-1:0] q);
  wire [N:0] carry;
  assign carry[0] = 1'b0;
  genvar i;
  generate
    for (i = 0; i < N; i = i + 1) begin : slice
      wire p = a[i] ^ b[i];
      assign sum[i] = p ^ carry[i];
      assign carry[i + 1] = p ? carry[i] : a[i];
      cell1 u(a[i], b[i], y[i]);
    end
    if (MODE) begin : clocked
      reg [N-1:0] last = 0;
      always @(posedge clk) last <= a;
      always @* q = last;
    end else begin : plain
      always @* q = a;
    end
    case (N) 4: ; default: assign y = 0; endcase
  endgenerate
endmodule
