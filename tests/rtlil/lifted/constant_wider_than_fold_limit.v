// --emit-rtlil: a constant wider than the old driver's fold limit (E1275);
// vera-next's fold has none (rest.md NX8, Q13). Gold: Yosys's read_verilog.
module top(input a, output y);
  parameter P = {1048577{1'b1}} == 0;
  assign y = P;
endmodule
