// --emit-rtlil: a block with local declarations.
//! inherited IEEE 1364-2005 9.8
//! reject E1255
module m(input clk, output reg q);
  always @(posedge clk) begin : b
    reg t;
    q <= ~q;
  end
endmodule
