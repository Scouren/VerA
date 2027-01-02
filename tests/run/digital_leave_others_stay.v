//@ args: --run
// A netlist of cells in nine instances, whose kernels are many small components. Some wait for the `<= #0.1` of their last edge when the data of others
// move, over cells with delays; one that has to know at once leaves its kernel then, and those that stay take the newer data for their next edge. There is
// a block that reads something its list leaves out (gck7e reads `se`): only then does anybody have to know at once.
`timescale 1ns/1ps
`define UNIT_DELAY #1
primitive udp_dff(out, in, clk, clr_, set_, NOTIFIER);
  output out; input in, clk, clr_, set_, NOTIFIER; reg out;
  table
     ?  ?  ?  ?  *  :  ?  :  x  ;
  endtable
endprimitive
primitive lib__udp_dff$P(Q, D, CLK);
  output Q; input D, CLK; reg Q;
  table
     0  (01)  :  ?  :  0  ;
  endtable
endprimitive
primitive lib__udp_dff$PR(Q, D, CLK, RESET);
  output Q; input D, CLK, RESET; reg Q;
  table
     *   b    0   :  ?  :  -  ;
     ?  (?0)  0   :  ?  :  -  ;
     1   r    0   :  ?  :  1  ;
  endtable
endprimitive
primitive lib__udp_dff$PS(Q, D, CLK, SET);
  output Q; input D, CLK, SET; reg Q;
  table
     ?   b  (?x)  :  1  :  1  ;
  endtable
endprimitive
primitive lib__udp_dlatch$P(Q, D, GATE);
  output Q; input D, GATE; reg Q;
  table
     1   x    :  1  :  1  ;
  endtable
endprimitive
primitive udp_mux2(out, in0, in1, sel);
  output out; input in0, in1, sel;
  table
     ?  1  1  :  1  ;
     ?  0  1  :  0  ;
  endtable
endprimitive
module lib_sky_dffr_prim1000(Q, D, CK, RN);
  output Q; input D, CK, RN;
  wire buf_Q; not not0(RESET, RN); lib__udp_dff$PR `UNIT_DELAY dff0(buf_Q, D, CK, RESET); buf buf0(Q, buf_Q);
endmodule
module lib_sky_dff_prim1000(Q, D, CK);
  output Q; input D, CK;
endmodule
module lib_sky_dffr_scan_prim1000(Q, D, CK, RN, SI, SE);
  output Q; input D, CK, RN, SI, SE;
endmodule
module lib_assign_500(Y, A, B);
  output Y; input A, B;
  specify
  endspecify
endmodule
module lib_udpmux_100(Y, A, B, C);
  output Y; input A, B, C;
  udp_mux2 u0(Y, A, B, C);
  specify
    (B => Y) = (0.1, 0.1);
  endspecify
endmodule
module lib_sky_dffs_prim1000(Q, D, CK, SN);
  output Q; input D, CK, SN;
endmodule
module lib_udpmux_150(Y, A, B, C);
  output Y; input A, B, C;
  specify
  endspecify
endmodule
module core(input clk, input ck2, input rst_n, input se, input [7:0] a, input [7:0] b, output [22:0] q);
  reg q42;
  reg gck7e;
  reg q20;
  reg q71;
  reg rs1, rs2;
  wire q12;
  wire q58;
  reg gck6e;
  reg q50;
  reg q65;
  reg q72;
  wire q60;
  lib_sky_dffr_prim1000 U5(.Q(q3), .D(n4), .CK(clk), .RN(rst_n));
  lib_assign_500 U52(.A(q43), .B(q23), .Y(n51));
  lib_sky_dffr_prim1000 U64(.Q(q62), .D(n63), .CK(gck6), .RN(rst_n));
  always @(negedge gck6) if (b[0]) q42 <= #0.1 b[0];
  lib_udpmux_100 U55(.A(n53), .B(a[1]), .C(q47), .Y(n54));
  always @(gck6 or q3) if (!gck6) gck7e = q3 | se; assign gck7 = gck6 & gck7e;
  lib_sky_dff_prim1000 U22(.Q(q21), .D(q3), .CK(gck6));
  lib_sky_dffr_prim1000 U49(.Q(q47), .D(n48), .CK(clk), .RN(rst_n));
  lib_sky_dffr_prim1000 U77(.Q(q76), .D(a[0]), .CK(gck7), .RN(rst_n));
  lib_sky_dffr_scan_prim1000 U40(.Q(q36), .D(n39), .CK(clk), .RN(rst_n), .SI(q28), .SE(se));
  assign #0.25 n4 = (b[0] & ~b[1]) | (b[1] & b[1]);
  always @(clk or rs2) if (!clk) gck6e = rs2 | se; assign #0.04 gck6 = clk & gck6e;
  always @(posedge gck7) if (!rst_n) q50 <= #0.1 1; else q50 <= #0.1 n54;
  lib_sky_dff_prim1000 U11(.Q(q9), .D(n10), .CK(clk));
  lib_udpmux_150 U75(.A(n73), .B(l41), .C(q67), .Y(n74));
  lib_sky_dffs_prim1000 U57(.Q(q56), .D(b[3]), .CK(clk), .SN(rs2));
  assign #0.25 n48 = (b[1] & ~a[4]) | (q3 & a[4]);
  assign q = {q76, q72, q71, q67, q65, q62, q60, q58, q56, q50, q47, q43, q42, l41, q36, q28, q23, q21, q20, q12, q9, q3, rs2};
endmodule
module top;
  reg clk, ck2, rst_n, se; reg [7:0] a = 8'h5b, b = 8'hc4; integer moved = 0;
  wire [22:0] q0; core u0(clk, ck2, rst_n, se, a ^ 8'h00, b, q0);
  wire [22:0] q1; core u1(clk, ck2, rst_n, se, a ^ 8'h2a, b, q1);
  wire [22:0] q2; core u2(clk, ck2, rst_n, se, a ^ 8'haf, b, q2);
  wire [22:0] q3; core u3(clk, ck2, rst_n, se, a ^ 8'h88, b, q3);
  wire [22:0] q4; core u4(clk, ck2, rst_n, se, a ^ 8'ha8, b, q4);
  wire [22:0] q5; core u5(clk, ck2, rst_n, se, a ^ 8'ha5, b, q5);
  wire [22:0] q6; core u6(clk, ck2, rst_n, se, a ^ 8'h1f, b, q6);
  wire [22:0] q7; core u7(clk, ck2, rst_n, se, a ^ 8'h77, b, q7);
  wire [22:0] q8; core u8(clk, ck2, rst_n, se, a ^ 8'hb4, b, q8);
  always @(negedge clk) a <= {a[6:0], a[7] ^ a[5] ^ a[4] ^ a[3]};
  always @(posedge clk) #1 b = {b[6:0], b[7] ^ b[5] ^ b[4] ^ b[3]};
  initial #1 clk = 0; always #5 clk = ~clk;
  initial begin rst_n = 1; #2 rst_n = 0; #36 rst_n = 1; #100 rst_n = 0; #10 rst_n = 1; end
  always @(negedge clk) if ($time > 0) $strobe("s %0t %b %b %b %b %b %b %b %b %b", $realtime, q0, q1, q2, q3, q4, q5, q6, q7, q8);
  initial #1507.99 begin $display("end %b %b %b %b %b %b %b %b %b %0d", q0, q1, q2, q3, q4, q5, q6, q7, q8, moved); $finish(0); end
endmodule