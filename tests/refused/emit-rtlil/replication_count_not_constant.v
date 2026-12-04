// --emit-rtlil: a replication count --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1233
module m(input [1:0] a, output [3:0] y);
  assign y = {a{1'b1}};
endmodule
