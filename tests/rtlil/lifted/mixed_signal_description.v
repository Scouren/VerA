// --emit-rtlil: natures and a discipline beside a module with no analog
// content: the old driver refused the file (E1200); vera-next lowers the
// module (rest.md NX8, Q13). Gold: Yosys's read_verilog from `module`.
//! lrm 7
nature Voltage;
  units = "V";
  access = V;
  abstol = 1u;
endnature
discipline electrical;
  potential Voltage;
enddiscipline
module top(input a, output y);
  assign y = a;
endmodule
