//@ check: vpi
//@ run: ieee1364_selects.c
//@ args: --std=1364-2005
// IEEE 1364-2005 26.6.6, 26.6.13, 26.6.24: assignments and primitives that drive a bit, a part or an array element
// are the drivers of just that, and have its value.
module leaf(input [1:0] in, output [0:3] q);
  assign q = {in, in};
endmodule
module top;
  reg a, b;
  wire [3:0] w;          // w[3] a gate, w[2:1] an assignment, w[0] nothing
  wire m [0:3];          // m[2] a gate, m[1] an assignment
  wire [7:0] n [0:1];    // n[1][6] a gate, n[0] an assignment
  wire [3:0] q;
  and g3(w[3], a, b);
  assign w[2:1] = {b, a};
  buf g2(m[2], a);
  assign m[1] = b;
  not g6(n[1][6], a);
  assign n[0] = 8'h5a;
  leaf u(.in({w[3], m[2]}), .q(q));
  initial begin
    a = 1;
    b = 1;
    #10 b = 0;
    #10 $finish(0);
  end
endmodule
