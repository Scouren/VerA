//@ args: --run --std=1364-2005
// IEEE 1364-2005 18.3 and 18.4: the ports of two instances, read back and printed. By the rules:
// a port expression gives an entry for each of its names, a null port none, `.f(g[2])` its bit
// under the port's name (18.4.2); the characters by what drives a port from inside and from
// outside (18.4.3.1): D U N Z from outside, L H X T from inside, f when both are off, F when
// nothing is connected; when both drive (18.4.3.2), 0 1 for one value with strengths of one
// range (7 to 5, 4 to 1), d u and l h for the side that is strong against a weak one, else
// A a B b C c ? for the pair of values.
`timescale 1ns / 1ns
module dut(input a, input [0:2] b, output reg q, output [3:0] y, inout z, inout nothing);
  reg en, v;
  assign y = {a, b};
  bufif1 (strong0, strong1) u(z, v, en);
endmodule
module forms(a, , {c, d}, .n(e), .f(g[2]), .nc());
  input a, c;
  input [3:0] d;
  output e;
  output [2:0] g;
  assign e = a, g = {a, 2'b01};
endmodule
module top;
  reg a, c, en, v;
  reg [0:2] b;
  reg [1:0] d;
  wire q, z, e, f, nn;
  wire [3:0] y;
  dut u(a, b, q, y, z, nn);
  forms u2(a, , {c, 2'b00, d}, e, f);
  bufif1 (pull0, weak1) t(z, v, en);
  reg [8*200:1] text;
  integer fd, n;
  initial begin
    $dumpports(u, u2, "ieee1364_evcd.out");
    a = 0; b = 3'b01x; c = 1; d = 2'bz1; u.q = 0;
    en = 0; u.en = 0; v = 0; u.v = 0;                       // f
    #1 en = 1; #1 v = 1; #1 v = 1'bx;                       // D 5 0, U 0 3, N 5 3
    #1 en = 0; u.en = 1; u.v = 0; #1 u.v = 1; #1 u.v = 1'bx;   // L, H, X
    #1 en = 1; u.v = 0; v = 0; #1 v = 1; #1 v = 1'bx;       // 0 (pull and strong), l (against weak), C
    #1 u.v = 1; v = 0; #1 v = 1; #1 v = 1'bx;               // A, h, c
    #1 u.v = 1'bx; v = 0; #1 v = 1; #1 v = 1'bx;            // a, b, ?
    #1 en = 0; u.en = 0; force z = 1; #1 release z;         // U: a force outside; f
    #1 a = 1'bz; b = 3'bzzz; u.q = 1'bz;                    // Z ZZZ T TTTT
    #1 a = 1'bx;
    #1 $dumpportsoff; #1 c = 0; #1 $dumpportson("ieee1364_evcd.out");
    #1 $dumpportsall; $dumpportsall("other");               // another file: ignored (18.3.7)
    #1 $dumpportsflush();
    fd = $fopen("ieee1364_evcd.out", "r");
    n = 0;
    while ($fgets(text, fd)) begin
      n = n + 1;
      if (n > 2) $write("%0s", text);
    end
  end
endmodule
