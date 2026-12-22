//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 12.3.9.2, 7.6 to 7.13: a port passes strengths on; wired nets, switch networks,
// charge sharing.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define S(n, net, w) begin $sformat(s,"%v",net); if (s !== w) begin $display("BAD %0s got=%0s want=%0s", n, s, w); bad=bad+1; end else good=good+1; end
module t; integer good,bad; initial begin good=0;bad=0; end reg [8*4:1] s; reg a,b,c,d,en; 
 // ports
 wire [1:0] vb; assign (pull1,weak0) vb[0]=a; assign (weak1,weak0) vb[1]=b; child c1(vb[0]); child c2(vb[1]); wire o1; weako w1(o1,a); wire [1:0] ov; weako w2(ov[1],a); assign ov[0]=1'b0; 
 wire oo; weako w3(oo,a); assign (pull1,pull0) oo = b; wire pp; pulldown (pp); padc p1(pp,a,en); wire lp; padc p2(lp,a,en); padc p3(lp,b,~en); 
 // wired logic with strengths (7.12): same strength level: and/or; different: stronger wins
 wand wa; assign (strong1,strong0) wa=a; assign (pull1,pull0) wa=b; wor wo; assign (weak1,weak0) wo=a; assign (weak1,weak0) wo=b; triand t2; assign (weak1,weak0) t2=a; assign (strong1,strong0) t2=b;
 // resistive chains
 wire r0,r1,r2,r3; assign r0=a; rtran(r0,r1); rtran(r1,r2); rtran(r2,r3); wire sp; supply1 vdd; supply0 gnd; pmos(sp,vdd,c); nmos(sp,gnd,c); wire rs; rpmos(rs,vdd,c); nmos(rs,gnd,d);
 wire inv1; pmos (inv1, vdd, a); nmos (inv1, gnd, a); wire nand2, mid; pmos (nand2,vdd,a); pmos(nand2,vdd,b); nmos(nand2,mid,a); nmos(mid,gnd,b);
 // dynamic: charge sharing
 trireg (large) big; trireg (small) sml; tranif1 (big, sml, c); assign big = en ? a : 1'bz; assign sml = d ? b : 1'bz;
 wire tg; cmos (tg,a,c,~c); wire tx; tranif1(tx,gnd,1'bx); pullup(tx); wire ty; tranif0 (ty,vdd,1'b1); pulldown (ty);
 trireg cap; nmos (cap,a,c); 
 initial begin a=1;b=1;c=0;d=0;en=1; #1; 
  `S("p0",c1.i,"Pu1") `S("p1",c2.i,"We1") `S("o1",o1,"We1") `S("ov",ov[1],"We1") `S("ov0",ov[0],"St0") `S("oo",oo,"Pu1") a=0;b=0; #1 `S("p0l",c1.i,"We0") `S("o1l",o1,"Pu0") a=0;b=1;#1 `S("oo2",oo,"PuX") a=1;b=0; #1 `S("oo3",oo,"Pu0")
  a=1;en=1;#1 `S("pp",pp,"St1") `S("ppi",p1.io,"St1") en=0; #1 `S("pp0",pp,"Pu0") `S("ppi0",p1.io,"Pu0") b=1; #1 `S("lp",lp,"St1") en=1; a=0; #1 `S("lp0",lp,"St0")
  a=1;b=0;#1 `S("wa",wa,"St1") `S("wo",wo,"We1") `S("t2",t2,"St0") a=0;b=1; #1 `S("wa2",wa,"St0") `S("t22",t2,"St1") a=1;b=1;#1 `S("wa3",wa,"St1") a=0;b=0;#1 `S("wo0",wo,"We0")
  a=1;#1 `S("r1",r1,"Pu1") `S("r2",r2,"We1") `S("r3",r3,"Me1") c=1;#1 `S("sp",sp,"St0") c=0; #1 `S("sp1",sp,"St1") d=0; #1 `S("rs",rs,"Pu1") d=1; #1 `S("rs0",rs,"St0")
  a=1;b=1; #1 `S("inv",inv1,"St0") `S("nand",nand2,"St0") b=0; #1 `S("nand1",nand2,"St1") a=1'bx; #1 `S("invx",inv1,"StX")
  c=0; en=1; a=1; d=1; b=0; #1; en=0; d=0; #1 `S("big",big,"La1") `S("sml",sml,"Sm0") c=1; #1 `S("big1",big,"La1") `S("sml1",sml,"La1") c=0; #1 `S("sml2",sml,"Sm1") `S("big2",big,"La1")
  a=1;c=1;#1 `S("tg",tg,"St1") c=0; #1 `S("tgz",tg,"HiZ") c=1'bx; #1 `S("tgx",tg,"StH") `S("tx",tx,"65X") `S("ty",ty,"Pu0")
  c=1;a=1;#1 `S("cap",cap,"St1") c=0; #1 `S("cap1",cap,"Me1") a=0; c=1'bx; #1 `S("capx",cap,"StL")
  $display("%0d good %0d bad",good,bad); end endmodule
module child(input i); endmodule module weako(output o, input a); assign (weak1,pull0) o=a; endmodule module padc(inout io, input a,e); bufif1(io,a,e); endmodule
