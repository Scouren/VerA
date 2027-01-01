// s is never 2 or 3, and only the writer of the module knows it.
module select(input [1:0] s, input a, input b, output reg y);
  always @* case (s)
    2'd0: y = a;
    2'd1: y = b;
  endcase
endmodule
