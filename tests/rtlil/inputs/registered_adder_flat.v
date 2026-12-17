// The design of ../hierarchy.v written without instances. tools/rtlil_check.py builds
// the compiled model of this module and compares its ports, step by step, with the
// RTLIL of the hierarchical one (the compiled model does not evaluate instances).
module registered_adder(clk, a, b, cin, s, cout, sq);
  input clk, a, b, cin;
  output s, cout, sq;
  reg sq;
  assign s = a ^ b ^ cin;
  assign cout = (a & b) | ((a ^ b) & cin);
  always @(posedge clk) sq <= s;
endmodule
