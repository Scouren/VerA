// --emit-rtlil: a replication count that is zero or negative.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1234
//! reject-next E1100
module m(input a, output [3:0] y);
  assign y = {0{a}};
endmodule
