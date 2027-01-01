// The same with the attribute: no latch.
module select_full(input [1:0] s, input a, input b, output reg y);
  always @* (* full_case *) case (s)
    2'd0: y = a;
    2'd1: y = b;
  endcase
endmodule
