// --emit-rtlil: a port expression --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.3.1
//! reject E1212
module m(.p(w[0]));
  input [1:0] w;
endmodule
