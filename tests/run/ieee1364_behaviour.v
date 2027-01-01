//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clauses 9 and 11: intra-assignment controls, the order of non-blocking updates,
// event controls on expressions and selects, assign, force and release, case, disable.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%0d want=%0d (%b) t=%0t", n, e, w, e, $time); bad=bad+1; end else good=good+1;
module t; integer good, bad; initial begin good=0;bad=0; end
 reg a,b,c,clk; reg [7:0] v,w,q,r; integer i,n,cnt,cnt2; reg [3:0] idx; event ev, ev2; reg [8*20:1] tr; time tm; real rl;
 reg [7:0] mem[0:7]; reg [15:0] big; reg [7:0] ma,mb;
 wire [7:0] sum = v + w; wire [7:0] net; assign net = v; wire [3:0] n4; assign n4[1:0] = v[1:0]; assign n4[3:2]=2'b10;
 integer pe,ne,an; initial begin pe=0;ne=0;an=0; end
 always @(posedge clk) pe=pe+1; always @(negedge clk) ne=ne+1; always @(clk) an=an+1;
 integer vp; initial vp=0; always @(posedge v) vp=vp+1; integer ex; initial ex=0; always @(v+w) ex=ex+1; integer sel; initial sel=0; always @(v[2]) sel=sel+1;
 integer orr; initial orr=0; always @(ev or ev2, posedge a) orr=orr+1; integer memc; initial memc=0; always @(mem[idx]) memc=memc+1;
 initial begin tr=0; #1000;
  v=1; tm=$time; v = #5 v+1; `E("intra",v,8'd2) `E("intraT",$time-tm,64'd5)
  v=3; w=9; v <= w; w <= v; `E("nb0",v,8'd3) #1 `E("nb1",v,8'd9) `E("nb2",w,8'd3)
  v<=1; v<=2; #1 `E("nborder",v,8'd2) v <= #3 7; v <= #1 5; #1 #0 ; #0; `E("nbd0",v,8'd2) #1 `E("nbd",v,8'd5) #2 `E("nbd3",v,8'd7)
  idx=2; mem[2]=0; mem[3]=0; mem[idx] <= 8'haa; idx=3; #1 `E("nbidx",mem[2],8'haa) `E("nbidx3",mem[3],8'h0)
  mem[1]=0; idx=1; mem[idx] = #2 8'h55; `E("bidx",mem[1],8'h55)
  fork begin idx=1; mem[1]=0; mem[5]=0; mem[idx] = #2 8'h66; end #1 idx=5; join `E("bidx2",mem[5],8'h66) `E("bidx21",mem[1],8'h0)
  // repeat event intra
  clk=0; v=1; fork v = repeat(3) @(posedge clk) 9; begin repeat(3) begin `E("rep",v,8'd1) #1 clk=1; #1 clk=0; end end join `E("rep9",v,8'd9)
  v=1; v = repeat(0) @(posedge clk) 4; `E("rep0",v,8'd4) v = repeat(-1) @(posedge clk) 5; `E("repn",v,8'd5)
  v=1; v <= repeat(2) @(posedge clk) 8; #1 clk=1; #1 clk=0; `E("nbrep",v,8'd1) #1 clk=1; #1 clk=0; `E("nbrep2",v,8'd8)
  // edges: 0->x,x->1, z
  clk=0; #1 pe=0; ne=0; an=0; clk=1'bx; #1 `E("0x",pe,1) clk=1; #1 `E("x1",pe,2) clk=1'bz; #1 `E("1z",ne,1) clk=1'bx; #1 `E("zx",pe*10+ne,21) `E("zxan",an,4) clk=0; #1 `E("x0",ne,2) clk=1'bz; #1 `E("0z",pe,3) clk=1; #1 `E("z1",pe,4) clk=0; clk=1; #1 `E("glitch",pe>=5||pe==4,1'b1)
  v=0; #1 vp=0; v=2; #1 `E("vp",vp,0) v=3; #1 `E("vp1",vp,1) v=8'hfe; #1 v=1; #1 `E("vp2",vp,2)
  w=0;v=4; #1 ex=0; sel=0; v=5; w=0; #1 `E("ex",ex,1) w=8'hff; v=6; #1 `E("sel",sel,0) v=0; #1 `E("sel1",sel,1)
  orr=0; a=0; ->ev; #1 ->ev2; #1 a=1; #1 `E("orr",orr,3)
  idx=0; mem[0]=1; mem[1]=1; #1 memc=0; idx=1; #1 `E("memc",memc,0) mem[1]=2; #1 `E("memc1",memc,1) idx=0; #1 `E("memc2",memc,2)
  // procedural continuous assign, force
  assign q = v+1; v=10; #1 `E("pca",q,8'd11) q=3; #1 `E("pca2",q,8'd11) v=20; #1 `E("pca3",q,8'd21) assign q=50; #1 `E("pca4",q,8'd50) v=1; #1 `E("pca5",q,8'd50)
  force q = v*2; #1 `E("frc",q,8'd2) v=4; #1 `E("frc2",q,8'd8) release q; #1 `E("rel",q,8'd50) deassign q; #1 `E("dea",q,8'd50) q=1; `E("dea2",q,8'd1)
  force q=7; #1 q=9; `E("frc3",q,8'd7) release q; `E("rel3",q,8'd7) q=9; `E("rel4",q,8'd9)
  force net=8'h3; #1 `E("fnet",net,8'd3) v=77; #1 `E("fnet2",net,8'd3) release net; `E("fnetr",net,8'd77)
  force n4[2]=1'b1; #1 `E("fbit",n4,4'b1101) release n4[2]; #1 `E("fbitr",n4,4'b1001) force n4[2:1]=2'b11; #1 `E("fps",n4,4'b1111) v=0; #1 `E("fps2",n4,4'b1110) release n4[2:1]; #1 `E("fps3",n4,4'b1000)
  force {q, n4} = 12'habc; #1 `E("fcat",q,8'hab) `E("fcat2",n4,4'hc) release {q,n4}; #1 `E("fcatr",q,8'hab) `E("fcatr2",n4,4'h8)
  assign {q,r} = {8'd1,8'd2}; #1 `E("acat",r,8'd2) deassign {q,r}; 
  // case
  v=8'bxz10_0101; i=0; case (v) 8'bxz100101: i=1; default: i=2; endcase `E("casex=",i,1) casez (v) 8'bx?1?0101: i=3; default: i=4; endcase `E("casez",i,3) casez(8'bz1) 8'b1: i=5; default i=6; endcase `E("casezz",i,5)
  casex (8'b1x) 8'b10: i=7; default: i=8; endcase `E("casex",i,7) case (1) a&&0: i=9; a: i=10; endcase `E("case1",i,10) case (4'b1111) -1: i=11; 4'hf: i=12; endcase `E("casew",i,12) case(1'bx) 1'b0,1'bx: i=13; endcase `E("casel",i,13)
  case (3'sb111) 4'sb1111: i=14; default: i=15; endcase `E("casesg",i,14) case (3'sb111) 4'b1111: i=14; 4'b0111:i=16; default: i=15; endcase `E("casemx",i,16)
  // loops
  n=0; for (i=0;i<5;i=i+1) n=n+i; `E("for",n,10) n=0; repeat(3'bx11) n=n+1; `E("repx",n,0) n=0; while(n<4) n=n+1; `E("wh",n,4) n=0; repeat(-3) n=n+1; `E("repneg",n,0) n=0; repeat (2.6) n=n+1; `E("repreal",n,3)
  if (1'bx) i=1; else i=2; `E("ifx",i,2) if (0.5) i=3; else i=4; `E("ifr",i,3) if (1'bz) i=1; else i=9; `E("ifz",i,9)
  // named block & disable
  i=0; begin : blk i=1; disable blk; i=2; end `E("dis",i,1) begin:brk for(i=0;i<10;i=i+1) begin:cont if(i==3) disable cont; if(i==6) disable brk; end end `E("dis2",i,6)
  // disable drops NBA? intra pending
  i=0; fork begin: fb #5 i=1; end #2 disable fb; join `E("disf",i,0)
  // wait
  a=0; fork wait(a) i=5; #3 a=1; join `E("wait",i,5) tm=$time; wait(a); `E("wait0",$time,tm)
  // event ctrl on expr
  fork begin @(v or w); i=77; end begin #1 w=w+1; end join `E("ector",i,77)
  // delay with real, x
  tm=$time; #1.5; `E("dr",$time-tm,64'd2) tm=$time; #(1'bx); `E("dx",$time,tm) #(0.4); `E("dr0",$time,tm) 
  // part select nba
  big=0; big[7:4]<=4'hf; big[11 -: 4] <= 4'ha; #1 `E("nbps",big,16'h0af0) i=6; big[i] <= 0; i=0; #1 `E("nbbit",big,16'h0ab0) {ma,mb} <= 16'h1234; #1 `E("nbcat",mb,8'h34)
  rl <= 3.7; #1 `E("nbr",$rtoi(rl*10),37)
  v=0; #1; v <= #2 1; #1 v=5; #1 #0; #0; #1 `E("nbover",v,8'd1)
  $display("%0d good %0d bad", good,bad); $finish; end endmodule
