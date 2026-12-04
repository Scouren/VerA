// --emit-rtlil: a casex or casez --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.5.1
//! reject E1262
module m(input clk, input [1:0] a, output reg q);
  always @(posedge clk) casez (a) 2'b1?: q <= 1'b1; default: q <= 1'b0; endcase
endmodule
