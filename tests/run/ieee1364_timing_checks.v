//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clause 15: the ends of every window, conditions with x, thresholds, timers, vectors.
`define N(n, sig, w) begin #0; if ((sig) !== (w)) begin $display("BAD %0s got=%b want=%b t=%0t", n, sig, w, $time); bad=bad+1; end else good=good+1; end
`timescale 1ns/1ns
module t; integer good,bad; initial begin good=0;bad=0; end reg clk,d,en,r; reg [3:0] v; k u(clk,d,en,r,v);
 task rst; begin #100 {u.s,u.h,u.sh,u.rc,u.rm,u.rr,u.sk,u.ts,u.fs,u.w,u.p,u.nc,u.sv,u.ed,u.wt,u.hx}=0; end endtask
 initial begin clk=0;d=0;en=1;r=0;v=0; rst;
  // setup window (Table 15-1): (ref-limit, ref) violation; at both ends none
  d=1; #10 clk=1; `N("s=",u.s,1'b0) rst; clk=0; rst; d=0; #9 clk=1; `N("s<",u.s,1'b1) rst; clk=0; rst; clk=1; d=1; `N("s0",u.s,1'b0) `N("h0",u.h,1'b1) rst; clk=0; rst;
  clk=1; #5 d=0; `N("h=",u.h,1'b0) rst; clk=0; rst; clk=1; #4 d=1; `N("h<",u.h,1'b1) rst; clk=0; rst;
  // setuphold 10/5 simult
  clk=1; d=0; `N("sh0",u.sh,1'b1) rst; clk=0; rst; d=1; #9 clk=1; `N("shs",u.sh,1'b1) rst; clk=0; rst;
  // conditions: en=0 disables; x condition with === / ==
  en=0; rst; d=0; #1 clk=1; `N("en0",u.w,1'b0) `N("cond",u.hx,1'b0) rst; en=1'bx; clk=0; rst; d=1; #1 clk=1; `N("enx",u.hx,1'b1) rst; clk=0; en=1; rst;
  // width
  clk=1; #7 clk=0; `N("w<",u.w,1'b1) rst; clk=1; #8 clk=0; `N("w=",u.w,1'b0) rst; clk=1; #2 clk=0; `N("wthr",u.wt,1'b0) rst; clk=1; #3 clk=0; `N("wthr3",u.wt,1'b1) rst;
  // period
  clk=1; #8 clk=0; #11 clk=1; `N("p",u.p,1'b1) rst; clk=0; rst; clk=1; #10 clk=0; #10 clk=1; `N("p=",u.p,1'b0) rst; clk=0; rst;
  // recovery: ref r posedge... data clk
  r=1; #5 clk=1; `N("rc",u.rc,1'b1) rst; clk=0; r=0; rst; r=1; #6 clk=1; `N("rc=",u.rc,1'b0) rst; clk=0;r=0;rst; clk=1; #3 r=1; `N("rm",u.rm,1'b1) rst; clk=0;r=0;rst; clk=1; #4 r=1; `N("rm=",u.rm,1'b0) rst; clk=0;r=0;rst; r=1; clk=1; `N("rr0",u.rr,1'b1) rst; clk=0;r=0;rst;
  // skew: data later than limit after ref
  clk=1; #12 d=~d; `N("sk=",u.sk,1'b0) #1 d=~d; `N("sk>",u.sk,1'b1) rst; clk=0; rst;
  // timeskew timer: violates at limit+1 w/o data event
  clk=1; #16 `N("ts",u.ts,1'b1) rst; clk=0; rst; clk=1; #15 d=~d; #5 `N("tsd",u.ts,1'b0) rst; clk=0; rst;
  // fullskew both orders
  d=~d; #21 `N("fs",u.fs,1'b1) rst; clk=0; rst;
  // nochange start -2? end 3
  clk=1; #5 d=~d; `N("nc",u.nc,1'b1) rst; clk=0; rst; d=~d; #3 clk=1; #10 clk=0; #4 d=~d; `N("nc0",u.nc,1'b0) rst;
  // vectors: any bit is one transition
  v=4'b0100; #3 clk=1; `N("sv",u.sv,1'b1) rst; clk=0; rst; r=1'bx; #2 clk=1; `N("ed",u.ed,1'b1) rst; clk=0; rst; r=1; #2 clk=1; `N("edx1",u.ed,1'b0)
  $display("%0d good %0d bad",good,bad); $finish(0); end endmodule
module k(input clk,d,en,r, input [3:0] v); reg s,h,sh,rc,rm,rr,sk,ts,fs,w,p,nc,sv,ed,wt,hx;
 specify $setup(d,posedge clk,10,s); $hold(posedge clk,d,5,h); $setuphold(posedge clk,d,10,5,sh); $width(posedge clk &&& en,8,0,w); $width(posedge clk,4,2,wt); $period(posedge clk,20,p); $recovery(posedge r,posedge clk,6,rc); $removal(posedge r,posedge clk,4,rm); $recrem(posedge r,posedge clk,6,4,rr); $skew(posedge clk,d,12,sk); $timeskew(posedge clk,d,15,ts); $fullskew(posedge clk,d,15,20,fs); $nochange(posedge clk,d,0,0,nc); $setup(v,posedge clk,5,sv); $setup(edge[0x,1x] r,posedge clk,5,ed); $setup(d,posedge clk &&& (en==1),5,hx); endspecify endmodule
