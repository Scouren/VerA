// --emit-rtlil: an analog or mixed-signal description --emit-rtlil does not lower.
//! lrm 7
//! reject E1200
nature Voltage;
  units = "V";
  access = V;
  abstol = 1u;
endnature
discipline electrical;
  potential Voltage;
enddiscipline
module m(input a);
endmodule
