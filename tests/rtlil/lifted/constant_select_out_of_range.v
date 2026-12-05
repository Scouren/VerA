// --emit-rtlil: a constant select outside the declared range reads x
// (IEEE 1364-2005 §5.2.1): `$shiftx`. The old driver refused it (E1243);
// vera-next lowers it (rest.md NX8, Q13). Gold: Yosys's read_verilog.
//! inherited IEEE 1364-2005 5.2.1
module top(input [3:0] a, output y);
  assign y = a[7];
endmodule
