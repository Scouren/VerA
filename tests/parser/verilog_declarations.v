//@ dump: ast
// IEEE 1364-2005 A.1.2, A.2: module headers and declarations. A declaration is a list:
// qualifiers first (modifier, bounds, strength, delay), then one ident or declarator
// per name.
(* top *) module decls #(parameter W = 8, parameter signed [3:0] S = -1, T = 2, parameter real R = 1.5)
   (input wire [W-1:0] a, b, output reg signed [W-1:0] q = 0, inout tri [1:0] io, output integer n);
  localparam integer L = W * 2, M = L + 1;
  parameter [7:0] P = 8'hA5;
  specparam tr = 1.5, tf = 1:2:3;
  wire w1, w2;
  wire [7:0] bus = a & b, other;
  tri1 (strong1, weak0) #(1, 2, 3) pulled = 1'b0;
  trireg (small) #5 cap;
  wand vectored [3:0] v;
  wor scalared signed [3:0] s;
  supply0 gnd;
  supply1 vdd;
  uwire u;
  reg r, mem [0:15], cube [0:3][0:7];
  reg signed [15:0] acc = 16'sd3;
  integer i, j = 5, arr [1:4];
  real x = 1.0, ys [0:1];
  time t;
  realtime rt;
  event e1, e2;
  genvar g, h;
endmodule

module ports_non_ansi(a, b, {c, d}, .e(f[3:0]), , .g());
  input [3:0] a;
  input signed b;
  output c, d;
  output reg [3:0] f;
  inout wire [1:0] z;
endmodule

macromodule empty_ports();
endmodule
