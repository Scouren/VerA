//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 6.1.3, 7.14 and clause 8: net, gate and assignment delays, charge decay, user-defined
// primitives; a sequential one sees changes at one time in the order they were made.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%b want=%b t=%0t", n, e, w, $time); bad=bad+1; end else good=good+1;
`timescale 1ns/100ps
module t; integer good, bad; initial begin good=0;bad=0; end
 reg a,b,c; reg [3:0] v; 
 wire #5 w1 = a; wire #(2,4) w2 = a; wire #(2,4,6) w3 = c ? a : 1'bz; wire [3:0] #(2,4) w4 = v; wire [3:0] #(2,4,1) w4z = c ? v : 4'bz;
 wire #3 nd; assign #2 nd = a; wire #(1.55) fr = a; wire #(1:2:3, 4:5:6) mm = a; 
 wire [3:0] o5; and #(3,5) g1(o1,a,b); bufif1 #(2,3,4) g2(o2,a,c); not #1 g3(o3,a); nmos #(1,2,3) g4(o4,a,c); buf #(3) g5[3:0](o5,v);
 trireg #(0,0,50) cap; assign cap = c ? a : 1'bz; wire #0 z0 = a;
 trireg (small) #(3,4,20) cap2; assign cap2 = c ? a : 1'bz;
 reg [3:0] tr; integer k; reg [63:0] t0; time last; always @(o1) last=$time; integer cg; initial cg=0; always @(w1) cg=cg+1;
 reg d, clk, r; wire q; primitive_ff ff(q, d, clk, r); latch3 #(2,3) l3(lq, a, c); srff (sq, a, b); mux1 (mo, a, b, c);
 initial begin a=0;b=1;c=1;v=0;d=0;clk=0;r=1; #100;
  a=1; #4.9 `E("w1",w1,1'b0) #0.1 #0 `E("w1b",w1,1'b1) a=0; #3 a=1; #10 `E("inert",cg,2) 
  // cg: x->0, 0->1 : 2
  a=0; #10 a=1; #1.9 `E("w2r",w2,1'b0) #0.1 #0 `E("w2r1",w2,1'b1) #10 a=0; #3.9 `E("w2f",w2,1'b1) #0.1 #0 `E("w2f",w2,1'b0) #10 a=1'bx; #1.9 `E("w2x",w2,1'b0) #0.1 #0 `E("w2x1",w2,1'bx) #10 a=0;
  #10 c=0; #1.9 `E("w3z",w3,1'b0) #4.0 `E("w3z5",w3,1'b0) #0.1 #0 `E("w3z6",w3,1'bz) #10 c=1; #4 #0 `E("w3f",w3,1'b0) #10 c=1'bx; #1.9 `E("w3x",w3,1'b0) #0.1 #0 `E("w3xx",w3,1'bx) c=1; #20
  v=4'b0101; #1.9 `E("w4",w4,4'b0) #0.1 #0 `E("w4r",w4,4'b0101) #10 v=4'b1010; #2 #0 `E("w4m",w4,4'b1010) #2 #0 `E("w4n",w4,4'b1010) #10 v=0; #3.9 `E("w4o",w4,4'b1010) #0.1 #0 `E("w4p",w4,4'b0) 
  #10 v=4'b0011; #10 c=0; #0.9 `E("w4z0",w4z,4'b0011) #0.1 #0 `E("w4z",w4z,4'bz) c=1; v=0; #20
  a=1; #4.9 `E("nd",nd,1'b0) #0.1 #0 `E("nd1",nd,1'b1) #20 a=0; #1.5 `E("fr",fr,1'b1) #0.1 #0 `E("fr1",fr,1'b0) #20 a=1; #1.9 `E("mm",mm,1'b0) #0.1 #0 `E("mm1",mm,1'b1) a=0; #4.9 `E("mmf",mm,1'b1) #0.1 #0 `E("mmf",mm,1'b0) #20
  t0=$time; a=1; #30 `E("g1r",last-t0,64'd3) t0=$time; b=0; #30 `E("g1f",last-t0,64'd5) t0=$time; b=1'bx; #30 `E("g1x",last-t0,64'd3) b=1; #30
  c=0; #3.9 `E("o2",o2,1'b1) #0.1 #0 `E("o2z",o2,1'bz) #10 c=1; #2 #0 `E("o2r",o2,1'b1) c=1'bx; #1.9 `E("o2x",o2,1'b1) #0.1 #0 `E("o2xx",o2,1'bx) c=1; #20
  c=0; #2.9 `E("o4",o4,1'b1) #0.1 #0 `E("o4z",o4,1'bz) c=1; #20
  a=1; #10 c=0; #49 `E("cap",cap,1'b1) #1 #0 `E("capd",cap,1'bx) c=1; #1 `E("capr",cap,1'b1) #10 c=0; #30 c=1; #1 c=0; #30 `E("cap3",cap,1'b1) c=1; #20
  a=0; #20 a=1; #2.9 `E("cap2",cap2,1'b0) #0.1 #0 `E("cap2r",cap2,1'b1) c=0; #19.9 `E("cap2h",cap2,1'b1) #0.2 `E("cap2d",cap2,1'bx) c=1; #20
  // udp
  r=1; #1 `E("ffr",q,1'b0) r=0; d=1; #1 clk=1; #1 `E("ff1",q,1'b1) d=0; #1 `E("ffh",q,1'b1) clk=0; #1 clk=1'bx; #1 `E("ffx",q,1'bx) clk=0; d=1; #1 clk=1; #1 `E("ff2",q,1'b1) r=1'bx; #1 `E("ffrx",q,1'bx) r=0;
  a=1;b=0;#1 `E("sr",sq,1'b1) a=0; #1 `E("srh",sq,1'b1) b=1; #1 `E("srr",sq,1'b0) a=1; #1 `E("srb",sq,1'bx) a=1'bz; b=0; #1 `E("srz",sq,1'bx) a=1; #1 a=0; c=0; b=0; #1 `E("mx",mo,1'b0) c=1; b=1; #1 `E("mx1",mo,1'b1) a=1; c=1'bx; #1 `E("mxx",mo,1'b1) a=0; #1 `E("mxx2",mo,1'bx)
  c=1; a=0; #10 a=1; #1.9 `E("l3",lq,1'b0) #0.1 #0 `E("l3r",lq,1'b1) a=0; #2.9 `E("l3f",lq,1'b1) #0.1 #0 `E("l3f1",lq,1'b0) c=0; a=1; #10 `E("l3h",lq,1'b0)
  $display("%0d good %0d bad", good,bad); $finish; end endmodule
primitive primitive_ff(output reg q, input d, clk, r); initial q=1'b1; table // d clk r : q : q+
 ? ? 1 : ? : 0; 0 r 0 : ? : 0; 1 r 0 : ? : 1; ? n 0 : ? : -; * ? 0 : ? : -; 0 (0x) 0 : 0 : 0; ? (1?) 0 : ? : -; ? ? n : ? : -; ? (x1) 0 : ? : -; endtable endprimitive
primitive latch3(q,d,e); output q; reg q; input d,e; table ? 0 : ? : -; 0 1 : ? : 0; 1 1 : ? : 1; endtable endprimitive
primitive srff(q,s,r); output q; reg q; input s, r; initial q=0; table 1 0 : ? : 1; 0 1 : ? : 0; 0 0 : ? : -; f 0 : 1 : -; endtable endprimitive
primitive mux1(o,a,b,s); output o; input a,b,s; table 0 ? 0 : 0; 1 ? 0 : 1; ? 0 1 : 0; ? 1 1 : 1; 0 0 x : 0; 1 1 x : 1; endtable endprimitive
