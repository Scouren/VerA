//@ args: --emit=rtlil
// A module instance is a cell whose type is the child module, with one `connect` per
// port, by name (the source connects by position). Every module of the input is
// written once, `h2`'s for its parameter value once more, and the one module nobody instantiates gets the `top`
// attribute. Three levels: registered_adder > full_adder > half_adder, and a clocked
// child beside the combinational ones.
// cosim: clean
module half_adder(a, b, s, c);
  input a, b;
  output s, c;
  parameter integer drive = 1;
  assign s = a ^ b;
  assign c = a & b;
endmodule
module full_adder(a, b, cin, s, cout);
  input a, b, cin;
  output s, cout;
  wire s1, c1, c2;
  half_adder h1(a, b, s1, c1);
  half_adder #(.drive(2)) h2(s1, cin, s, c2);
  assign cout = c1 | c2;
endmodule
module dff(clk, d, q);
  input clk, d;
  output q;
  reg q;
  always @(posedge clk) q <= d;
endmodule
module registered_adder(clk, a, b, cin, s, cout, sq);
  input clk, a, b, cin;
  output s, cout, sq;
  full_adder add(a, b, cin, s, cout);
  dff keep(clk, s, sq);
endmodule
