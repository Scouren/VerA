//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clause 16: IOPATH with bits, edges, COND, CONDELSE, RETAIN and pulse limits,
// DEVICE, INTERCONNECT by source, NETDELAY, PORT of one bit; timing checks by Table 16-2.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%b want=%b t=%0t", n, e, w, $time); bad=bad+1; end else good=good+1;
`timescale 1ns/100ps
module t; integer good,bad; initial begin good=0;bad=0; end
 reg [3:0] a; reg s, a1, clk, d, en, e, r, x1,x2,e1,e2; wire [3:0] y1,y5; wire y2,q,dy,dz,y6; wire n1,n2,l1y,l2y,l3y; wire [1:0] l4y; reg x3; reg [1:0] vv;
 vec u1(a,y1); cnd u2(a1,s,y2); edg u3(clk,d,q); dev u4(a1,s,dy,dz); vec u5(a,y5); lim u6(a1,y6);
 drv d1(x1,e1,n1), d2(x2,e2,n1); drv d3(x3,1'b1,n2); load l1(n1,l1y), l2(n2,l2y), l3(n2,l3y); vload l4(vv,l4y);
 chk u7(clk,d,e,en); chk2 u8(clk,d,r);
 initial begin $sdf_annotate("ieee1364_sdf.sdf"); a=0;a1=0;s=0;clk=0;d=0;en=0;e=0;r=0;x1=0;x2=0;e1=1;e2=0;x3=0;vv=0; #200;
  a=4'b1111; #0.9 `E("v0",y1,4'b0000) #0.2 `E("v1",y1,4'b0010) #2.8 `E("v2",y1,4'b0010) #0.2 `E("v3",y1,4'b0011) #2.8 `E("v4",y1,4'b0011) #0.2 `E("v5",y1,4'b1111) `E("dv",y5,4'b0000) #2 `E("dv2",y5,4'b1111)
  #50 a=0; #1.1 `E("f1",y1,4'b1101) #4.8 `E("f2",y1,4'b1101) #0.2 `E("f3",y1,4'b1100) #1 `E("f4",y1,4'b0000) #50
  s=0; #50 a1=1; #7.9 `E("else",y2,1'b0) #0.2 `E("else1",y2,1'b1) #50 s=1; #50 a1=0; #5.9 `E("cond",y2,1'b1) #0.2 `E("cond1",y2,1'b0) #50 a1=1; #4.9 `E("condr",y2,1'b0) #0.2 `E("condr1",y2,1'b1) #50 
  d=1; #50 clk=1; #2.9 `E("ed",q,1'b0) #0.2 `E("ed1",q,1'b1) #50 clk=0; d=0; #50 clk=1; #3.9 `E("edf",q,1'b1) #0.2 `E("edf1",q,1'b0) #50
  a1=0; s=0; #50 a1=1; s=1; #1.9 `E("dz",dz,1'b0) #0.2 `E("dz1",dz,1'b1) #0.8 `E("dy",dy,1'b0) #0.2 `E("dy1",dy,1'b1) #50 a1=0; #4.9 `E("dyf",dy,1'b1) #0.2 `E("dyf1",dy,1'b0) #50
  a1=1; #1 a1=0; #6 `E("rej",y6,1'b0) #50 a1=1; #3 a1=0; #3.1 `E("err",y6,1'bx) #3 `E("err0",y6,1'b0) #50 a1=1; #5 a1=0; #1.1 `E("pass",y6,1'b1) #5 `E("pass0",y6,1'b0) #50
  x1=1; #1.9 `E("ic",l1y,1'b0) #0.2 `E("ic1",l1y,1'b1) #50 e1=0; x2=0; #50 e2=1; #4.9 `E("ic2",l1y===1'b0,1'b0) #0.2 `E("ic3",l1y,1'b0) x3=1; #2.9 `E("nd",l2y,1'b0) #0.2 `E("nd1",{l2y,l3y},2'b11) vv=2'b11; #0.1 `E("pb",l4y,2'b01) #3.7 `E("pb1",l4y,2'b01) #0.3 `E("pb2",l4y,2'b11)
  #200 clk=0; e=0; #100; u7.ns=0; u7.nh=0; u7.nw=0; u7.nk=0; u7.nf=0; u7.nc=0; u7.nn=0; d=~d; #4 clk=1; #1 `E("su",u7.ns,1'b1) `E("nosu2",u7.nn,1'b0) #1.5 d=~d; #0.1 `E("ho",u7.nh,1'b1) #1 clk=0; #0.1 `E("wi",u7.nw,1'b1) `E("cno",u7.nc,1'b0) #100 en=1; #1 d=~d; #6 clk=1; #3 clk=0; #0.1 `E("cn0",u7.nc,1'b0) #100 clk=1; #5 d=~d; #6 clk=0; #0.1 `E("cn",u7.nc,1'b1) `E("sk",u7.nk,1'b0) #60 d=~d; #0.1 clk=1; u7.nk=0; #55 d=~d; #0.1 `E("sk1",u7.nk,1'b1)
  #100 clk=0; r=0; #100 u8.n1=0; u8.n2=0; d=~d; #5.5 clk=1; #0.1 `E("sh",u8.n1,1'b1) #1.5 d=~d; #0.1 `E("sh2",u8.n1,1'b0) #50 clk=0; #50 r=1; #3 clk=1; #0.1 `E("rr",u8.n2,1'b1) u8.n2=0; #2 r=0; #1 r=1; #0.1 `E("rr2",u8.n2,1'b1) u8.n2=0; #50 r=0; clk=0; #50 clk=1; #6 r=1; #0.1 `E("rr3",u8.n2,1'b0)
  $display("%0d good %0d bad",good,bad); $finish(0); end endmodule
module vec(input [3:0] a, output [3:0] y); assign y=a; specify (a=>y)=1; endspecify endmodule
module cnd(input a,s, output y); buf(y,a); specify if (s==1'b1) (a=>y)=1; ifnone (a=>y)=1; endspecify endmodule
module edg(input clk,d, output reg q); initial q=0; always @(posedge clk) q<=d; specify (posedge clk=>(q:d))=1; (negedge clk=>(q:d))=9; endspecify endmodule
module dev(input a,b, output y,z); and #1 (y,a,b); assign z=b; endmodule
module lim(input a, output y); buf(y,a); specify (a=>y)=1; endspecify endmodule
module drv(input x,e, output y); bufif1(y,x,e); endmodule module load(input a, output y); buf(y,a); endmodule module vload(input [1:0] v, output [1:0] y); assign y=v; endmodule
module chk(input clk,d,e,en); reg ns,nh,nw,nk,nf,nc,nn; specify $setup(d,posedge clk,1,ns); $hold(posedge clk,d,1,nh); $width(posedge clk,1,0,nw); $skew(clk,d,1000,nk); $fullskew(clk,e,100,100,nf); $setup(d &&& (en==1), negedge clk, 1, nc); $setup(d, negedge clk, 0, nn); endspecify endmodule
module chk2(input clk,d,r); reg n1,n2; specify $setuphold(posedge clk,d,1,1,n1); $recrem(posedge r, posedge clk, 1,1,n2); endspecify endmodule
