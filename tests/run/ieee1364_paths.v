//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clause 14: path delays by transition, per bit of a vector, conditions, ifnone, pulses.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%b want=%b t=%0t", n, e, w, $time); bad=bad+1; end else good=good+1;
`timescale 1ns/100ps
module t; integer good, bad; initial begin good=0;bad=0; end
 reg a,b,c,s,clk,d,en; reg [3:0] v; wire o1,o2,q,z,m,e1,sb; wire [3:0] p; wire sum;
 m1 u1(o1,a); m2 u2(q,clk,d,b); m3 u3(z,a,en); m4 u4(m,a,b,s); m5 u5(p,v); m6 u6(sb,a,b); m7 u7(e1,a); m8 u8(o2,a); m9 u9(w9,a,b); mA uA(wA,a); mB uB(wB,a); mC uC(wC,a,b);
 initial begin a=0;b=0;c=0;s=0;clk=0;d=0;en=1;v=0; #100;
 a=1; #2.9 `E("r",o1,1'b0) #0.1 #0 `E("r1",o1,1'b1) #20 a=0; #4.9 `E("f",o1,1'b1) #0.1 #0 `E("f1",o1,1'b0) #20 a=1'bx; #2.9 `E("x",o1,1'b0) #0.1 #0 `E("x1",o1,1'bx) a=0; #20
 // inertial pulse: shorter than delay is dropped
 a=1; #2 a=0; #1.1 `E("pulse",o1,1'b0) #20 
 d=1; clk=1; #3.9 `E("ckq",q,1'b0) #0.1 #0 `E("ckq1",q,1'b1) #20 b=1; #1 #0 `E("rst",q,1'b0) #0 b=0; clk=0; #20
 a=1; en=1; #20 en=0; #2.9 `E("tz",z,1'b1) #0.1 #0 `E("tz1",z,1'bz) #20 a=0; en=1; #3.9 `E("tl",z,1'bz) #0.1 #0 `E("tl1",z,1'b0) #20 en=0; #3 #0 `E("t0z",z,1'bz) #20 a=1;en=1; #1.9 `E("tz1a",z,1'bz) #0.1 #0 `E("tz1b",z,1'b1) #20 
 // conditional
 s=0;a=0;b=0;#20 a=1; #1.9 `E("c0",m,1'b0) #0.1 #0 `E("c0r",m,1'b1) #20 s=1; #20 b=1; #4.9 `E("c1",m,1'b0) #0.1 #0 `E("c1r",m,1'b1) #20 a=0; #20 s=0; #6.9 `E("cs",m,1'b1) #0.1 #0 `E("cs1",m,1'b0) s=1; b=0; #20 
 v=4'b0001; #1.9 `E("par",p,4'b0) #0.1 #0 `E("par1",p,4'b0001) #20 v=4'b0011; #2 #0 `E("par2",p,4'b0011) #20 v=4'b1110; #2.0 #0 `E("parm",p,4'b1111) #1 #0 `E("parn",p,4'b1110) #20
 // two inputs change: smallest of the latest
 a=0;b=0;#20 a=1; #1 b=1; #1.9 `E("late",sb,1'b0) #0.1 #0 `E("late1",sb,1'b1) #20 
 a=0; #30 a=1; #2 `E("ed",e1,1'b0) #1 #0 `E("ed1",e1,1'b1) a=0; #20 a=1; #1.5 a=0; #3.6 `E("ppl",o2,1'b0) #20 
 a=1; #4 a=0; #1.1 `E("pp",o2,1'b1) #20 a=1; #3 a=0; #2.1 `E("ppx",o2,1'bx) #3.0 `E("ppx2",o2,1'b0) #20
 a=0; b=0; #20 a=1; #2.9 `E("if1",w9,1'b0) #0.1 #0 `E("if1b",w9,1'b1) #20 a=0; #20 b=1; #20 a=1; #1.9 `E("if2",w9,1'b0) #0.1 #0 `E("if2b",w9,1'b1) 
 a=0; #20 a=1; #4.9 `E("dl",wA,1'b0) #0.1 #0 `E("dl1",wA,1'b1) #20 a=0; #20 a=1; #6.9 `E("dl2",wB,1'b0) #0.1 #0 `E("dl2b",wB,1'b1) a=0;b=0; #20 a=1;b=1; #4 #0 `E("mc",wC,1'b1)
 $display("%0d good %0d bad",good,bad); $finish(0); end endmodule
module m1(output o, input a); buf(o,a); specify (a=>o)=(3,5); endspecify endmodule
module m2(output reg q, input clk,d,r); always @(posedge clk or posedge r) q<=r?0:d; specify (posedge clk=>(q:d))=4; (posedge r=>(q:1'b0))=1; endspecify initial q=0; endmodule
module m3(output z, input a,en); bufif1(z,a,en); specify (a,en*>z)=(2,4,3,2,3,4); endspecify endmodule
module m4(output m, input a,b,s); assign m=s?b:a; specify if(!s)(a=>m)=2; if(s)(b=>m)=5; ifnone (a=>m)=9; (s=>m)=7; endspecify endmodule
module m5(output [3:0] p, input [3:0] v); assign p=v; specify (v=>p)=(2,3); endspecify endmodule
module m6(output o, input a,b); and(o,a,b); specify (a=>o)=5; (b=>o)=2; endspecify endmodule
module m7(output o, input a); assign #1 o=a; specify (a=>o)=3; endspecify endmodule
module m8(output o, input a); buf(o,a); specify specparam PATHPULSE$=(2,4); (a=>o)=5; endspecify endmodule
module m9(output o, input a,b); buf(o,a); specify if(b)(a=>o)=2; ifnone (a=>o)=3; endspecify endmodule
module mA(output o, input a); wire i; buf #4 (i,a); buf #1 (o,i); specify (a=>o)=3; endspecify endmodule
module mB(output o, input a); specify (a=>o)=5; endspecify sB x(o,a); endmodule module sB(output o,input a); buf #7(o,a); endmodule
module mC(output o, input a,b); and(o,a,b); specify (a=>o)=6; (b=>o)=4; endspecify endmodule
