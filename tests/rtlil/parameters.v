//@ args: --emit=rtlil
// cosim: clean
// One module per set of parameter values, named as Yosys names them; a digest when the name
// would be long. A defparam reaches a module of its own.
module scale #(parameter W = 4, parameter signed [7:0] K = -3, parameter NAME = "none") (input [W-1:0] a, output [W+3:0] y);
  localparam TWICE = 2 * K;
  assign y = a * K + TWICE + (NAME == "some");
endmodule
module wrap(input [3:0] a, output [7:0] y);
  scale inner(.a(a), .y(y));
endmodule
module parameters(input [7:0] a, output [7:0] p, q, output [11:0] r, output [7:0] s, t, u);
  scale plain(.a(a[3:0]), .y(p));
  scale #(4) same(.a(a[3:0]), .y(q));                       // given, though equal to the default
  scale #(.W(8), .K(5), .NAME("some")) long(.a(a), .y(r));
  scale #(.K(5)) k5(.a(a[7:4]), .y(s));
  wrap w0(.a(a[3:0]), .y(t)), w1(.a(a[3:0]), .y(u));
  defparam w1.inner.K = 7;
endmodule
