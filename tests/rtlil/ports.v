//@ args: --emit=rtlil --std=1364-2005
// cosim: clean --std=1364-2005
// Ports: expressions as ports, names that differ from the net, sizes that differ, ports left
// open, arrays of instances, a tristate bus through an inout port.
module pair({hi, lo}, .sel(s), .out({y, extra}), );
  input [1:0] hi; input lo, s; output y; output [1:0] extra;
  assign y = s ? lo : hi[1], extra = hi;
endmodule
module bus(inout [3:0] io, input en, input [3:0] d, output [3:0] back);
  assign io = en ? d : 4'bz;
  assign back = ~io;
endmodule
module swapped(.a(b), .b(a));                    // ports with each other's names
  input b; output a;
  assign a = ~b;
endmodule
module narrow(input signed [3:0] a, output signed [3:0] y);
  assign y = a;
endmodule
`unconnected_drive pull1
module pulled(input a, output y);
  assign y = a;
endmodule
`nounconnected_drive
module ports(input [2:0] v, input s, input [7:0] a, output [2:0] o, output signed [7:0] w, output [7:0] arr, output p, x, output [3:0] b0, b1);
  wire [3:0] shared;
  pair u0(v, s, o, );
  narrow u1(.a(a), .y(w));                       // a loses bits, y is extended by its sign
  narrow n[1:0](.a(a), .y(arr));                 // half each
  swapped u3(.a(s), .b(x));
  pulled u2(.a(), .y(p));
  bus m0(.io(shared), .en(s), .d(a[3:0]), .back(b0)), m1(shared, ~s, a[7:4], b1);
endmodule
