//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clause 7: gates and switches, drive and charge strengths, their resolution (7.10,
// 7.12), strengths of the bits of vectors.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define C(n, f, e, w) begin $sformat(t.s, f, e); if (t.s !== w) begin $display("BAD %0s got=%0s want=%0s", n, t.s, w); t.bad=t.bad+1; end else t.good=t.good+1; end
module t; reg [8*400:1] s; integer good, bad; initial begin good=0;bad=0; end
 // strengths
 reg a,b,c,d,e; reg [7:0] v;
 wire w1; assign (strong1, weak0) w1 = a; assign (weak1, strong0) w1 = b;
 wire (pull1, pull0) w2 = a; assign (weak1, weak0) w2 = b;
 wire w3; bufif1 (strong1, strong0) (w3, a, c); pullup (w3);
 wire w4; nmos n1(w4, a, c); wire w5; rnmos (w5, a, c); wire w6; cmos (w6,a,c,d); wire w7; rcmos (w7,a,c,d);
 wire w8; pmos(w8,a,c); wire w9; notif0 (w9,a,c); wire w10; not (weak1, supply0) (w10,a);
 wand wa; assign wa=a; assign wa=b; wor wo; assign wo=a; assign wo=b; triand ta; assign ta=a, ta=b; trior to; assign to=a, to=b;
 tri0 t0; assign t0 = c ? a : 1'bz; tri1 t1; assign t1 = c ? a : 1'bz;
 trireg (small) ts; assign ts = c ? a : 1'bz; trireg (large) tl; assign tl = c ? a : 1'bz; trireg tm; assign tm = c? a : 1'bz;
 supply0 s0; supply1 s1; wire ss0; assign (supply1, supply0) ss0 = 1;
 wire w11 = a; wire w12; assign (highz1, strong0) w12 = a; wire w13; assign (strong1, highz0) w13 = a;
 // tran chain
 wire p,q,rr; assign p = c ? a : 1'bz; tran (p,q); rtran (q, rr);
 wire u1,u2; assign u1 = a; tranif1 (u1,u2,c); wire u3; rtranif0 (u1,u3,c);
 // ambiguous
 wire am; bufif0 (strong1, weak0) (am, a, d);
 wire am2; bufif1 (strong1, strong0) (am2, a, d); bufif1 (weak1, weak0)(am2, b, 1'b1);
 wire two; assign (strong1,strong0) two = a; assign (strong1,strong0) two = b;
 wire pulls; pulldown (supply0) (pulls); assign pulls = a;
 wire [3:0] gx; and an[3:0] (gx, v[3:0], {4{a}}); 
 wire ga,gb,gc,gd,ge,gf; and (ga, a,b,c); nand (gb,a,b); or (gc,a,b,c); nor (gd,a,b); xor (ge,a,b,c); xnor (gf,a,b,c);
 wire buf1,buf2; buf (buf1,buf2,a); 
 wire [1:0] vec; assign (weak0, pull1) vec[0] = a; assign (supply0, supply1) vec = {b, 1'bz};
 initial begin a=0;b=1;c=1;d=0;e=0;v=8'hff; #1;
  `C("w1","%v", w1,"WeX") a=1; b=0; #1 `C("w1b","%v", w1,"StX") a=1;b=1; #1 `C("w1c","%v",w1,"St1") a=0;b=0; #1 `C("w1d","%v",w1,"St0")
  a=1;b=0;#1 `C("w2","%v",w2,"Pu1") a=1'bz; #1 `C("w2z","%v",w2,"We0") a=1'bx; #1 `C("w2x","%v",w2,"PuX") b=1; #1 `C("w2x1","%v",w2,"PuX")
  a=0;c=1; #1 `C("w3","%v",w3,"St0") c=0; #1 `C("w3z","%v",w3,"Pu1") c=1'bx; #1 `C("w3x","%v",w3,"65X") a=1; #1 `C("w3x1","%v",w3,"561")
  a=1;c=1; #1 `C("w4","%v",w4,"St1") `C("w5","%v",w5,"Pu1") c=1'bx; #1 `C("w4x","%v",w4,"StH") `C("w5x","%v",w5,"PuH") a=0; #1 `C("w4xl","%v",w4,"StL") c=0; #1 `C("w4z","%v",w4,"HiZ")
  a=1;c=0;d=1; #1 `C("w6","%v",w6,"HiZ") c=1; #1 `C("w6b","%v",w6,"St1") `C("w7","%v",w7,"Pu1") c=0;d=0;#1 `C("w6c","%v",w6,"St1") `C("w8","%v",w8,"St1") `C("w9","%v",w9,"St0")
  a=0; #1 `C("w10","%v",w10,"We1") a=1;#1 `C("w10b","%v",w10,"Su0") a=1'bz; #1 `C("w10x","%v",w10,"73X")
  a=1'bx; b=0; #1 `C("wa","%b",wa,"0") `C("wo","%b",wo,"x") b=1; #1 `C("wa1","%b",wa,"x") `C("wo1","%b",wo,"1") a=1'bz; #1 `C("waz","%b",wa,"1") b=1'bz; #1 `C("wazz","%b",wa,"z") `C("ta","%b",ta,"z") `C("to","%b",to,"z")
  c=0; #1 `C("t0","%v",t0,"Pu0") `C("t1","%v",t1,"Pu1") a=1; c=1; #1 `C("t01","%v",t0,"St1") c=1'bx; #1 `C("t0x","%b",t0,"x")
  c=1; a=1; #1 c=0; #1 `C("ts","%v",ts,"Sm1") `C("tl","%v",tl,"La1") `C("tm","%v",tm,"Me1") c=1;a=0; #1 c=0; #1 `C("ts0","%v",ts,"Sm0")
  `C("s0","%v",s0,"Su0") `C("s1","%v",s1,"Su1") `C("ss0","%v",ss0,"Su1")
  a=1; #1 `C("w12","%v",w12,"HiZ") `C("w13","%v",w13,"St1") a=0; #1 `C("w12b","%v",w12,"St0") `C("w13b","%v",w13,"HiZ") a=1'bx; #1 `C("w12x","%v",w12,"StL") `C("w13x","%v",w13,"StH")
  c=1; a=1; #1 `C("q","%v",q,"St1") `C("rr","%v",rr,"Pu1") `C("u2","%v",u2,"St1") `C("u3","%v",u3,"HiZ") c=0; #1 `C("u2z","%v",u2,"HiZ") `C("u3b","%v",u3,"Pu1")
  a=1; b=0; d=1'bx; #1 `C("am","%v",am,"StH") `C("am2","%v",am2,"36X") a=0; #1 `C("amL","%v",am,"WeL") `C("am2b","%v",am2,"630") a=1'bx; #1 `C("amx","%v",am,"36X")
  a=0;b=1; #1 `C("two","%v",two,"StX") `C("pulls","%v",pulls,"Su0") 
  a=1; v=8'b1x0z; #1 `C("gx","%b",gx,"1x0x") a=0; #1 `C("gx0","%b",gx,"0000")
  a=1;b=1'bz;c=1; #1 `C("ga","%b",ga,"x") `C("gb","%b",gb,"x") `C("gc","%b",gc,"1") `C("gd","%b",gd,"0") `C("ge","%b",ge,"x") b=1; #1 `C("ge","%b",ge,"1") `C("gf","%b",gf,"0") `C("buf","%b",{buf1,buf2}, "11")
  a=1; b=0; #1 `C("vec","%v",vec[0],"Pu1") `C("vec1","%v",vec[1],"Su0")
  $display("%0d good %0d bad", good,bad); end endmodule
