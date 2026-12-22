//@ check: vpi
//@ run: ieee1364_objects.c
//@ args: --std=1364-2005
// The objects and relations of IEEE 1364-2005 26.6 that a first test did not reach.
`timescale 1ns / 100ps
`celldefine
`default_nettype tri
module cell_m(a, .b({b1, b0}), , .c(c[2:1]), q);
  input wire [3:0] a;
  input wire b1, b0;
  output wire [2:0] c;
  output reg q;
  assign c = 3'b101;
  initial q = 0;
endmodule
`endcelldefine
`default_nettype wire
primitive inv(o, i);
  output o; input i;
  table 0 : 1; 1 : 0; endtable
endprimitive
primitive dff(q, c, d);
  output q; reg q; input c, d;
  table (01) 0 : ? : 0; (01) 1 : ? : 1; (0x) ? : ? : -; (x1) ? : ? : -; n ? : ? : -; ? * : ? : -; endtable
endprimitive
module sp(input i, input d, input en, output w);
  assign w = i;
  specify
    (posedge i *> w) = (2, 3);
    $setuphold(posedge i &&& en, d, 4, 5);
  endspecify
endmodule
module top;
  reg [7:0] v = 8'h3c;
  reg r, e;
  reg [3:0] mem [1:0][0:2];
  integer ints [4:7];
  wire vectored [3:0] vec;
  wire scalared [3:0] sca;
  wire (pull0, weak1) #3 nd = r;
  wire [1:0] cc;
  wire [3:0] sum, inp;
  wire x1, x2, x3, o1, qb;
  tri1 t1;
  parameter signed [7:0] P = v2(3);
  function signed [5:0] v2; input [3:0] n; v2 = n + 1; endfunction
  task tk; input [2:0] ti; output to; to = ti[0]; endtask
  assign #(1, 2) sum = {inp[3:1], r & e};
  assign inp = v[5:2];
  cell_m u(.a(sum), .b({x1, r}), .c(cc), .q(qb));
  nand #(2, 3) g[2:0](sum[0], v[2:0], r);
  tranif1 #1 sw[1:0](x1, x2, {e, r});
  inv i1(o1, r);
  dff d1(t1, r, e);
  sp sp1(r, v[0], e, x3);
  initial begin : main
    reg [7:0] w;
    #1 w = (v + 1) * 2 - v2(v[3:0]);
    if (!(r && e) || v[7:4] == 4'd3) tk(w[2:0], r);
    $display;
    w = {2{v[3], ~r}} ? v[r +: 2] : mem[r][1];
    ints[w] = w;
  end
endmodule
