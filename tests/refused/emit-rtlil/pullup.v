// --emit-rtlil: a pullup or pulldown --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 7.8
//! reject E1209
module m(inout a);
  pullup p(a);
endmodule
