//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 7.1.5, 7.1.6, 12.1.2: arrays of gates, primitives, switches and modules whose
// terminals are names, selects, concatenations and words of net arrays; the right-hand index of
// the range takes the least significant bits.
primitive inv(o, a);
  output o; input a;
  table 0 : 1; 1 : 0; endtable
endprimitive
module cell_net(output [1:0] y, input [1:0] a, input c);
  assign y = c ? a : 2'b00;
endmodule
module cell_reg(output reg [1:0] y, input [1:0] a);
  always @* y = ~a;
endmodule
module top;
  integer good, bad;
  reg [3:0] v;
  reg [1:0] t;
  wire [7:0] w;
  wire a, b, c, d, e, f;
  wire [3:0] m [0:1];
  wire [3:0] g, h, i, j, k;
  wire [0:3] up;
  tri [3:0] p, q;
  and u1[3:0] (w[5:2], v, 1'b1);
  not #1 u2[0:3] ({a, b, c, d}, v);
  buf u3[3:0] (m[1], v);
  bufif1 u4[1:0] ({e, f}, t, 1'b1);
  inv u5[3:0] (g, v);
  inv u6[1:0] (m[0][2:1], t);
  cell_net c1[1:0] (h, v, 1'b1);
  cell_net c2[1:0] ({i[0], i[1], i[3:2]}, {t, v[1:0]}, {1'b1, 1'b0});
  cell_reg c3[1:0] ({j[1:0], j[3:2]}, v);
  cell_reg c4[0:1] (up, v);
  bufif1 dr[3:0] (p, v, 1'b1);
  tran tr[3:0] (p, {q[0], q[1], q[3:2]});
  tranif1 ti[1:0] ({k[3], k[0]}, p[1:0], t);
  task check(input ok, input [8*8:1] name);
    if (ok === 1'b1) good = good + 1;
    else begin bad = bad + 1; $display("BAD %0s", name); end
  endtask
  initial begin
    good = 0; bad = 0; v = 4'b0010; t = 2'b01;
    #5;
    check(w === 8'bzz0010zz, "gates"); check({a, b, c, d} === 4'b1101, "concat"); check(m[1] === 4'b0010, "word");
    check({e, f} === 2'b01, "bufif"); check(g === 4'b1101, "udp"); check(m[0] === 4'bz10z, "udp part");
    check(h === 4'b0010, "modules"); check(i === 4'b0010, "slices"); check({i[0], i[1], i[3:2]} === 4'b0100, "slices2");
    check(j === 4'b0111, "reg out"); check(up === 4'b1101, "upward");
    check({q[0], q[1], q[3:2]} === 4'b0010, "tran"); check({k[3], k[0]} === 2'bz0, "tranif");
    v = 4'b1001; #5 check({q[0], q[1], q[3:2]} === 4'b1001, "tran2"); check({k[3], k[0]} === 2'bz1, "tranif2"); check(j === 4'b1001, "reg out2");
    $display("%0d good %0d bad", good, bad);
  end
endmodule
