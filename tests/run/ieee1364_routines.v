//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clauses 10 and 12: static and automatic tasks and functions, constant functions,
// parameters, generate blocks and names.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%0d want=%0d (%b) t=%0t", n, e, w, e, $time); t.bad=t.bad+1; end else t.good=t.good+1;
module t; integer good, bad; initial begin good=0;bad=0; end
 integer i,j,k; reg [7:0] v,w; reg signed [7:0] sv; real r;
 task st(input integer a, output integer b, inout integer c); integer loc; begin if (loc===32'bx) loc=0; loc=loc+1; b=a+loc; c=c+1; end endtask
 task automatic au(input integer a, output integer b); integer loc; begin if (loc===32'bx) loc=0; loc=loc+1; #2 b=a+loc; end endtask
 task automatic fact(input integer n, output integer f); integer q; if (n<=1) f=1; else begin fact(n-1,q); f=n*q; end endtask
 function automatic integer ff(input integer n); ff = n<=1 ? 1 : n*ff(n-1); endfunction
 function [3:0] trunc4(input [7:0] a); trunc4=a; endfunction function signed [3:0] sg(input a); sg=-1; endfunction
 function real rf(input real x, input integer y); rf = x*y; endfunction function noarg(input dummy); noarg=1; endfunction
 function integer stat(input integer a); integer acc; begin if (a==0) acc=0; else acc=acc+a; stat=acc; end endfunction
 function [7:0] part(input [7:0] a); begin part=0; part[3:0]=a[7:4]; part[7]=a[0]; end endfunction
 function integer clog2(input integer n); integer m; begin m=n-1; for(clog2=0;m>0;clog2=clog2+1) m=m>>1; end endfunction
 localparam LG=clog2(1000); wire [LG-1:0] lgw;
 task outsel(output [3:0] o, output [3:0] p); begin o=4'ha; p=4'h5; end endtask
 task noargs; i=42; endtask task lateout(output integer o); begin o=1; #3 o=2; end endtask
 task tdis; begin i=1; disable tdis; i=2; end endtask task slow(input integer d); begin #d k=k+1; end endtask
 initial begin #10; j=5; st(1,i,j); `E("st",i,2) `E("sti",j,6) st(1,i,j); `E("st2",i,3) `E("hloc",st.loc,2)
  fork au(1,i); #1 au(10,j); join `E("au",i,2) `E("au2",j,11) fact(6,i); `E("fact",i,720) `E("ff",ff(7),5040)
  `E("t4",trunc4(8'hab)+8'd0,8'h0b) `E("sg",sg(0)+0,-1) r=rf(2.5,3); `E("rf",$rtoi(r*10),75) r=rf(3,2.6); `E("rf2",$rtoi(r),9) i=stat(0); i=stat(5); i=stat(6); `E("stat",i,11) `E("part",part(8'h31),8'h83) `E("lg",LG,10)
  outsel(v[7:4],w[3:0]); `E("os",v[7:4],4'ha) {v,w}=0; outsel({v[0],w[2:0]},v[7:4]); `E("os2",v,8'h51) `E("os3",w[2:0],3'd2) noargs; `E("na",i,42) i=0; fork lateout(i); #1 `E("late",i,0) join `E("late2",i,2)
  tdis; `E("tdis",i,1) k=0; fork slow(5); slow(2); join `E("slow",k,2)  fork begin slow(9); k=100; end #1 disable slow; join `E("dslow",k,100)
  `E("p1",u1.A,8'd3) `E("p1b",u1.B,6) `E("p2",u2.A,8'd44) `E("p2b",u2.B,88) `E("p3",u3.A,8'd9) `E("p3b",u3.B,7) `E("dp",u4.A,8'd77) `E("dpb",u4.B,154) `E("p5r",$rtoi(u5.R*10),25) `E("neg",u5.S,-4'sd3) 
  `E("g0",g[0].x.A,8'd0) `E("g3",g[3].x.A,8'd9) `E("gnest",go[1].gi[2].y,12) `E("gif",gt.z,1)  `E("gc",gcase.c,2)
  `E("arr",a4[2].A,8'd5) `E("up",u1.upv(0),1234) `E("sc",sc.x.y,3) sc.x.y=8; `E("sc2",sc.x.y,8) `E("tph",u1.sum,100) `E("def",dd[1].x.A,8'd61) `E("lp",u4.L,155) `E("order",ord.A,8'd2)
  $display("%0d good %0d bad", good,bad); $finish; end
 integer upval; initial upval=1234;
 sub u1(); sub #(300) u2(); sub #(.B(7),.A(9)) u3(); defparam u4.A=77; sub #(5) u4(); sub #(.R(2.5),.S(-3)) u5(); sub #(5) a4[3:0]();
 genvar gv, gw; generate for(gv=0;gv<4;gv=gv+1) begin:g sub #(gv*gv) x(); end for(gv=0;gv<2;gv=gv+1) begin:go for(gw=0;gw<3;gw=gw+1) begin:gi integer y; initial y=10*gv+gw; end end
  if (LG==10) begin:gt integer z; initial z=1; end else begin:gt integer z; initial z=2; end 
  case (LG) 9: begin:gcase integer c; initial c=1; end 10,11: begin:gcase integer c; initial c=2; end default: begin:gcase integer c; initial c=3; end endcase
  if (1) begin integer q; initial q=5; end 
  for(gv=0;gv<2;gv=gv+1) begin:dd sub x(); defparam x.A=60+gv; end endgenerate
 defparam ord.A=1; defparam ord.A=2; sub ord();
 initial begin:sc begin:x integer y; y=3; end end
endmodule
module sub #(parameter [7:0] A=3, parameter B=2*A, parameter real R=1, parameter signed [3:0] S=0)(); localparam L=B+1; integer sum; initial begin sum=0; begin:lp integer n; for(n=0;n<100;n=n+1) sum=sum+1; end end
 function integer upv(input x); upv=t.upval; endfunction endmodule
