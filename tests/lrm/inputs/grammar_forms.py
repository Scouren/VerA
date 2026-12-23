#!/usr/bin/env python3
"""Legal and illegal forms of the productions of Annex A (LRM VAMS-2023), each compiled with
`vamsc --run --stop-after=elab`: a legal form (L) is accepted, an illegal one (X) is an error.
Whether a form is legal comes from the grammar and the text of the clause, never from vamsc.

    python3 tests/lrm/inputs/grammar_forms.py <vamsc>
"""
import os, re, subprocess, sys, tempfile

T = []
def L(p, *srcs):
    T.extend((p, True, s) for s in srcs)
def X(p, *srcs):
    T.extend((p, False, s) for s in srcs)

M=lambda b,ports='',pre='': pre+'module m%s; electrical a,b,g; ground g; %s endmodule'%(ports,b)
A=lambda s,d='':M(d+' real x,y; integer i,j; string st; analog begin '+s+' end')
# A.1.2
L('A.1.2','(* top *) module m; endmodule','macromodule m(p); inout p; electrical p; endmodule','module m #(parameter real r=1)(p); inout p; electrical p; analog I(p)<+V(p)/r; endmodule',
  'module m(inout electrical p, input electrical q); endmodule','module m(); endmodule','module m; ; endmodule' if 0 else 'module m; endmodule')
X('A.1.2','module ; endmodule','module m endmodule','module m;','module m #()(p); inout p; endmodule','module m(inout p; output q); endmodule','endmodule','module m(p) inout p; endmodule','module m; endmodule;','analog x=1;','module m; module n; endmodule endmodule')
# A.1.3
L('A.1.3','module c(.x(p)); inout p; electrical p; endmodule module m; electrical a; c u(.x(a)); endmodule','module c(p[1:0],p[2]); inout [2:0] p; electrical [2:0] p; endmodule module m; electrical [1:0] a; electrical b; c u(a,b); endmodule','module c({p,q}); inout p,q; electrical p,q; endmodule','module c(p,,q); inout p,q; electrical p,q; endmodule','module c(.x()); endmodule',
 'module c((* k=1 *) inout electrical p); endmodule')
X('A.1.3','module c(p+q); inout p,q; endmodule','module c(.x p); inout p; endmodule','module c(p[1); inout [1:0]p; endmodule','module c({}); endmodule','module c(1); endmodule')
# A.1.4
L('A.1.4',M('(* a *) parameter real r=1; (* b=2 *) localparam q=2; aliasparam rr=r; genvar i; for(i=0;i<2;i=i+1) begin:s electrical n; analog V(n)<+i; end if(q==2) begin end else begin end case(q) 1:; default:; endcase analog V(a)<+1; analog initial begin end'),
  M('generate if(1) analog V(a)<+1; endgenerate'),M('event e; time t; realtime rt; reg r; integer i; real x; branch(a,b) ab; analog function real f; input x; real x; f=x; endfunction'))
X('A.1.4',M('generate generate endgenerate endgenerate'),M('generate parameter p=1; endgenerate'),M('analog;'),M('V(a)<+1;'),M('x=1;'),M('generate specify endspecify endgenerate'))
# A.1.6
nd=lambda n,rest='':n+' '+rest+' module m; endmodule'
L('A.1.6',nd('nature N; units="V"; access=VV; abstol=1u; endnature'),nd('nature N units="V"; access=VV; abstol=1u; endnature'),nd('nature N:Voltage; abstol=1m; endnature'),nd('nature N:electrical.potential; abstol=1m; endnature'),nd('nature N:electrical.flow; endnature'),nd('nature N; units="V"; access=VV; abstol=1u; my_attr=3; other="x"; huge=1e3*2; endnature'),
  nd('nature N; units="V"; access=VV; abstol=1u; ddt_nature=N2; idt_nature=N2; endnature nature N2; units="V/s"; access=V2; abstol=1; endnature'))
X('A.1.6',nd('nature N; units="V"; access=VV; abstol=1u endnature'),nd('nature ; units="V"; endnature'),nd('nature N:; endnature'),nd('nature N:electrical.domain; endnature'),nd('nature N; units; endnature'),nd('nature N; units="V"; access=VV; abstol=1u;'),nd('nature N; units=V; access=VV; abstol=1u; endnature'),nd('nature N; units="V"; access="VV"; abstol=1u; endnature'),nd('nature N; access=VV; abstol=1u; endnature'),nd('nature N; units="V"; access=VV; endnature'),nd('nature N; units="V"; abstol=1u; endnature'),nd('nature N; units="V"; access=VV; abstol="x"; endnature'),nd('nature N; units="V"; access=VV; abstol=1u; abstol=2u; endnature'),
  'module m; nature N; units="V"; access=VV; abstol=1u; endnature endmodule')
# A.1.7
L('A.1.7',nd('discipline D; potential Voltage; flow Current; enddiscipline'),nd('discipline D potential Voltage; enddiscipline'),nd('discipline D; domain discrete; enddiscipline'),nd('discipline D; domain continuous; potential Voltage; potential.abstol=1m; flow Current; flow.abstol=1p; enddiscipline'),nd('discipline D; enddiscipline'),nd('discipline D; flow Current; enddiscipline'))
X('A.1.7',nd('discipline D; potential Voltage enddiscipline'),nd('discipline D; domain analog; enddiscipline'),nd('discipline D; current Current; enddiscipline'),nd('discipline ; enddiscipline'),nd('discipline D; potential Nope; enddiscipline'),nd('discipline D; potential Voltage; potential Current; enddiscipline'),nd('discipline D; domain discrete; potential Voltage; enddiscipline'),nd('discipline D; potential.abstol=1; enddiscipline'),nd('discipline D; abstol=1; enddiscipline'),nd('discipline D; potential Voltage; '))
# A.1.8
cm='connectmodule c1(o,i); output o; electrical o; input i; \\logic i; parameter real v=1; analog V(o)<+v*i; endmodule connectmodule c2(i,o); input i; electrical i; output o; \\logic o; reg o; initial o=0; endmodule connectmodule c3(p,q); inout p; electrical p; inout q; \\logic q; endmodule '
cr=lambda b:cm+'connectrules r; '+b+' endconnectrules module m; endmodule'
L('A.1.8',cr('connect c1;'),cr('connect c1 merged; connect c2 split;'),cr('connect c1 #(.v(2));'),cr('connect c1 split #(.v(2)) input \\logic , output electrical;'),cr('connect c1 #(2) \\logic , electrical;'),cr('connect c3 inout electrical, inout \\logic ;'),cr(''),
 'discipline d1; potential Voltage; flow Current; enddiscipline discipline d2; potential Voltage; flow Current; enddiscipline connectrules r; connect d1, d2 resolveto d1; connect electrical, d2 resolveto exclude; endconnectrules module m; endmodule',cr('connect c1 #(.v(2)); connect c2;'))
X('A.1.8',cr('connect c1'),cr('connect;'),cr('connect c1 both;'),cr('connect c1 #();'),cr('connect electrical, electrical resolveto;'),cr('connect c1 input \\logic ;'),cr('connect c1 input \\logic , input electrical;'),cr('connect nope;'),cr('connect electrical resolveto electrical, electrical;'),cr('merged c1;'),cm+'connectrules ; endconnectrules module m; endmodule',cr('connect m;'),cr('connect c1 #(.zz(2));'))
# A.1.9
ps=lambda b,pre='': 'module d(p); inout p; electrical p; parameter real r=1; parameter real q=2; (* desc="g" *) real gm; analog begin gm=1/r; I(p)<+V(p)*gm; end endmodule '+pre+'(* x *) paramset s d; '+b+' endparamset module m; electrical a; s u(a); endmodule'
L('A.1.9',ps('parameter real k=2; .r=k;'),ps('localparam real k=2; .r=k; .q=k*2+1;'),ps('parameter real k=2 from (0:10); aliasparam kk=k; .r=k>1?k:1;'),ps('parameter real k=2; integer n; real y; begin y=k*2; if(y>1) y=2; end .r=y;') if 0 else ps('parameter real k=2; real y; .r=k; y=k;') if 0 else ps('parameter real k=2; .$mfactor=2; .r=-k;'),
  ps('parameter real k=1; real g2; .r=k; g2=.gm*2;') if 0 else ps('parameter k=1; .r=k;'))
X('A.1.9',ps('parameter real k=2; .r=k'),ps('parameter real k=2; r=k;'),ps('parameter real k=2; .nope=k;'),ps('parameter real k=2; .r=V(a);'),ps('parameter real k=2; analog x=1;'),ps('parameter real k=2; .r=k; .r=k;'),'paramset s; parameter k=1; endparamset module m; endmodule','paramset s nope; parameter k=1; .r=k; endparamset module m; electrical a; s u(a); endmodule')
# A.2.1.1
L('A.2.1.1',M('parameter p=1; parameter signed q=-1; parameter [3:0] r=4; parameter signed [3:0] s=-2; parameter integer t=1; parameter real u=1.5; parameter realtime v=1.0; parameter time w=3; parameter string z="a"; localparam aa=1,bb=2; localparam real cc=2;'),M('parameter real p=1 from [0:inf) exclude 5 exclude (6:7]; parameter integer n=3 from (-inf:10) exclude [4:5]; parameter string k="a" from \'{"a","b"}; parameter string k2="c" exclude \'{"a"};'),M('parameter real v[0:2]=\'{1,2,3}; parameter integer w[1:0]=\'{1,2} from [0:9];'),M('parameter real a1=1, a2=a1*2 from [0:10], a3=3;'),M('parameter real x=1:2:3;'))
X('A.2.1.1',M('parameter;'),M('parameter p;'),M('parameter p=;'),M('parameter real integer p=1;'),M('parameter p=1'),M('parameter real p=1 from [0:1;'),M('parameter real p=1 from 5;'),M('parameter real p=1 from {0,1};'),M('parameter real p=1 include [0:1];'),M('parameter real [3:0] p=1;'),M('parameter real p=1 from (inf:0);'),M('parameter real v[0:2]={1,2,3};') ,M('parameter real v[0:2]=\'{1,2};'),M('parameter event p=1;'),M('parameter p=1; parameter p=2;'),M('localparam p;'),M('aliasparam p;'),M('aliasparam q=nope;'),M('aliasparam q=1;'),M('parameter p=x;'))
# A.2.1.2
P=lambda b,l='p':'module m(%s); %s endmodule'%(l,b)
L('A.2.1.2',P('inout electrical p;'),P('inout electrical [3:0] p;'),P('input wire p;'),P('input electrical wire p;') if 0 else P('input signed [3:0] p;'),P('output reg p;'),P('output reg [1:0] p=1;'),P('output integer p;'),P('output integer p=3;'),P('output time p;'),P('input wreal p;'),P('inout p,q; electrical p,q;','p,q'),P('input logic p;') if 0 else P('input \\logic p;'),P('input \\logic wire signed [3:0] p;'),P('output \\logic reg [1:0] p;'))
X('A.2.1.2',P('inout p'),P('inout;'),P('inout real p;'),P('input reg p;'),P('inout reg p;'),P('input integer p;'),P('inout [3] p;'),P('output reg wire p;'),P('input p; output p;'),P('inout q;'),P(''),P('input nope p;'))
# branches
L('A.2.1.3',M('branch (a,b) x,y; branch (a) z; branch (a,b) k[1:0];'),M('electrical [3:0] v,w; branch (v[0],b) x; branch (v[1:0],w[3:2]) y; branch (v,w) z; branch(v,b) t;'),'module m(p); inout p; electrical p; branch (<p>) pb; analog if(I(pb)>1) $strobe("x"); endmodule','module c(p); inout p; electrical p,n; endmodule module m; electrical a; c u(a); branch (u.n,a) x; branch (u.n) y; endmodule')
X('A.2.1.3',M('branch (a,b);'),M('branch () x;'),M('branch (a,b,g) x;'),M('branch a,b x;'),M('branch (a,nope) x;'),M('electrical [3:0] v; electrical [1:0] w; branch (v,w) z;'),M('branch (a,b) x'),M('branch (<a>) x;') ,M('branch (a,b) x,;'),M('real r; branch (r,b) x;'),M('electrical [3:0] v; branch (v[7],b) x;'))
# nets
L('A.2.1.3n',M('electrical [3:0] v; electrical c=1.5; electrical [1:0] d; ground electrical h;') if 0 else M('electrical [3:0] v; electrical c=1.5;'),M('electrical h; ground h;'),M('ground electrical h;'),M('ground electrical [1:0] h;'),M('wire \\logic w; wire \\logic signed [3:0] #2 s;') if 0 else M('wire \\logic w;'),M('wreal w; wreal [1:0] v;') if 1 else 0,M('tri [3:0] t; trireg (small) c; wand (strong0,pull1) k=1; uwire u;'),M('wire vectored [3:0] t; wire scalared signed [3:0] s;'),M('trireg \\logic (large) signed [1:0] #(1,2,3) q;'),M('reg \\logic r; reg \\logic signed [3:0] s;'))
X('A.2.1.3n',M('electrical;'),M('electrical [3:0];'),M('electrical 3x;'),M('ground;'),M('ground nope;'),M('nope z;'),M('electrical signed z;'),M('wire (small) k;'),M('wire (strong0,strong0) k=1;'),M('wire vectored k;'),M('electrical z z2;'),M('wreal signed w;'))
L('A.2.2',M('real x=1.5,y[3:0],z[0:1]=\'{1.0,2.0},w[0:1][1:0]; integer i=3,j[0:2]=\'{1,2,3}; time t[1:0]; realtime r=2.0; string s="x",q[0:1]; event e,f[1:0];'))
X('A.2.2',M('real x[3];'),M('real x[];'),M('real [3:0] x;'),M('integer signed x;'),M('real x[0:1]=1.0;'),M('real x=\'{1.0};'),M('integer i=;'),M('real x[0:1]=\'{1.0};'),M('string [3:0] s;'),M('event e=1;'),M('real a;'))
# function
F=lambda f,use='x=1;':M(f+' real x; analog begin '+use+' end')
L('A.2.6',F('analog function real f; input a,b; real a,b; begin f=a*b; end endfunction','x=f(1,2);'),F('analog function f; input a; real a; f=a; endfunction','x=f(1);'),F('analog function string f; input a; integer a; f="k"; endfunction'),F('analog function real f; input a; output o; inout io; real a,o,io; begin o=a; io=io+1; f=a; end endfunction','begin real y,z; end') if 0 else F('analog function real f; inout [0:1] v; real v[0:1]; f=v[0]; endfunction'),F('analog function real f; input a; real a; parameter real k=2; f=a*k; endfunction','x=f(1);'),F('analog function real f; input a; real a; if(a>1) return 2; else f=1; endfunction','x=f(1);'),
  F('function automatic [3:0] f; input [3:0] a; f=a; endfunction function integer g2(input integer a); g2=a; endfunction function real h(input real a, input [1:0] b); h=a; endfunction'))
X('A.2.6',F('analog function integer f; input a; integer a; begin : k integer q; q=a; f=q; end endfunction','x=f(1);'),  # 4.7.1: no named blocks
  F('analog function real f; input a; real a; endfunction'),F('analog function real f; f=1; endfunction'),F('analog function real f; input a; real a; begin f=a; f=2; end f=3; endfunction'),F('analog function real f; input a; real a; V(a)<+1; endfunction'),F('analog function real f; input a; real a; f=V(b); endfunction'),F('analog function real f; input a; real a; f=ddt(a); endfunction'),F('analog function real f; input a; real a; @(initial_step) f=a; endfunction'),F('analog function time f; input a; real a; f=a; endfunction'),F('analog function real f(input real a); f=a; endfunction'),F('analog function real; input a; real a; f=a; endfunction'),F('analog function real f; input a; real a; f=a;'),F('analog function automatic real f; input a; real a; f=a; endfunction'),F('analog function real f; input a; real a; f=f(a); endfunction','x=f(1);'),F('analog function real f; input a; real a; f=a; endfunction','x=f(1,2);'),F('analog function real f; input a; real a; f=x; endfunction'),F('analog function real f; input a; f=a; endfunction','x=f(1);') if 0 else F('analog function real f; input a; real a; reg r; f=a; endfunction'))

D='electrical [3:0] v; branch (a,b) ab; branch (v,g) vv; parameter real r=2; parameter real pa[0:1]=\'{1,2}; real x,y,ar[0:3],m2[0:1][0:2]; integer i,j; string st; genvar gv; reg q; '
M=lambda s,d='':'module leaf(p); inout p; electrical p,n; branch(p,n) lb; analog begin I(lb)<+V(lb); I(n)<+V(n); end endmodule module m; electrical a,b,g; ground g; '+D+d+' leaf u(a); initial q=0; '+s+' endmodule'
A=lambda s,d='':M('analog begin '+s+' end',d)
def E(p,ok,bad):
    L(p,*[A('x='+e+';') for e in ok]); X(p,*[A('x='+e+';') for e in bad])
# A.4.1
C='module c(p,n); inout p,n; electrical p,n; parameter real r=1; parameter integer k=1; analog I(p,n)<+V(p,n)/r; endmodule '
I=lambda s:C+'module m; electrical a,b,g; ground g; electrical [1:0] v; '+s+' analog V(a,g)<+1; endmodule'
L('A.4.1',I('c u(a,b);'),I('c #(2) u(a,b), w(b,g);'),I('c #(.r(2),.k(3)) u(.p(a),.n(b));'),I('c #(.r()) u(a,b);'),I('c #(2,3) u(a,);'),I('c u(,);'),I('c u(.p(a),.n());'),I('c u[1:0](v,b);'),I('c #(.$mfactor(2)) u(a,b);'),I('c u((* x *) a,(* y=1 *) b);'),I('c u();') ,I('c #(.r(1:2:3)) u(a,b);'))
X('A.4.1',I('c (a,b);'),I('c u;'),I('c u(a,b)'),I('c #() u(a,b);'),I('c #(2,.k(1)) u(a,b);'),I('c u(a,.n(b));'),I('c #(.r) u(a,b);'),I('c u(a,b,g);'),I('c u(.z(a));'),I('c u(.p(a),.p(b));'),I('c #(1,2,3,4) u(a,b);') if 0 else I('c #(.zz(1)) u(a,b);'),I('c #2 u(a,b);'),I('c u[1](a,b);'),I('nope u(a,b);'),I('c u(a,b) w(a,b);'),I('c #(.$nope(1)) u(a,b);'),I('c u(.p(a) .n(b));'))
# A.4.2
G=lambda s:I('genvar i,j; '+s)
L('A.4.2',G('for(i=0;i<2;i=i+1) c u(v[i],b);'),G('for(i=0;i<2;i=i+1) begin : k c u(v[i],b); end'),G('for(i=1;i>=0;i=i-1) begin for(j=0;j<i;j=j+1) begin:z c u(a,b); end end'),G('if(1) c u(a,b); else ;'),G('if(0) ; else if(1) begin end'),G('case(1) 0,1: c u(a,b); default ; endcase'),G('case(2) default: c u(a,b); endcase'),G('generate for(i=0;i<2;i=i+1) begin end if(1) ; endgenerate'),G('generate endgenerate'))
X('A.4.2',G('for(i=0;i<2) c u(a,b);'),G('for(i=0;i<2;i++) c u(a,b);'),G('for(k=0;k<2;k=k+1) c u(a,b);'),G('if 1 c u(a,b);'),G('case(1) endcase'),G('if(1) begin'),G('for(i=0;j<2;i=i+1) c u(a,b);'),G('generate c u(a,b);'),G('genvar;'),G('begin c u(a,b); end'),G('if(V(a)>1) c u(a,b);'),G('repeat(2) c u(a,b);'))
# A.6.2/3/4
L('A.6.3',A(''),A('begin end'),A('begin : k real z; parameter real pz=2; integer l; string s2; z=pz; end'),A('(* a *) begin (* b=1 *) x=1; end'),A('if(1) ; else ;'),M('analog x=1;'),M('analog initial begin x=1; if(x>0) y=1; end'))
X('A.6.3',A('begin real z; z=1; end'),A('begin : k x=1; real z; end'),A('begin x=1;'),A('fork x=1; join'),A('begin : 1 end'),A('begin : k reg z; end'),A('begin : k electrical z; end'),A('begin : k x=1; end : k'),A(';') if 0 else A('x=1 y=2;'),A(','),M('analog initial V(a)<+1;'),M('analog initial x=V(a);'),M('analog initial @(initial_step) x=1;'))
L('A.6.2',A('x=1; ar[1]=2; m2[1][2]=3; ar=\'{1,2,3,4}; ar=ar; i=2; st="a"; ar[i]=1;'))
X('A.6.2',A('x<=1;'),A('x=#1 1;'),A('assign x=1;'),A('{x,y}=1;'),A('r=1;'),A('V(a)=1;'),A('x+=1;'),A('x++;'),A('a=1;'),A('x[0]=1;'),A('ar=1;'),A('ar=\'{1,2};'),A('i[0]=1;') if 0 else A('force x=1;'),A('deassign x;'),A('gv=1;'),A('st=1.5+"a";') if 0 else A('x=;'),A('=1;'),A('q=1;'))
# A.6.5
ev=lambda e,s='x=1;':A('@('+e+') '+s)
L('A.6.5',ev('initial_step'),ev('initial_step("ac","dc")'),ev('final_step("tran")'),ev('cross(V(a)-1)'),ev('cross(V(a)-1,+1)') ,ev('cross(V(a)-1,0,1n,1m,1)'),ev('above(V(a)-1,1n,1m,1)'),ev('timer(1n)'),ev('timer(1n,2n,1p,1)'),ev('timer(1n,,1p)'),ev('initial_step or final_step'),ev('initial_step, timer(1n)'),ev('posedge q'),ev('q'),ev('e or negedge q') .replace('leaf u(a);','leaf u(a); event e;'),A('@e x=1;','event e;'),ev('initial_step',';'),ev('initial_step','begin : k integer l; l=1; end'),ev('initial_step','if(1) x=1; else y=2;'),ev('initial_step','case(i) 1:x=1; endcase'),ev('initial_step','$strobe("x");'),A('begin : k @(initial_step) disable k; end'),A('@(initial_step) -> e;','event e;'),ev('initial_step','for(i=0;i<2;i=i+1) x=i;'))
X('A.6.5',ev(''),ev('cross(V(a)-1,,1n)'),ev('above(V(a)-1,,1m)'),ev('absdelta(V(a),0.1)'),  # 5.10.3: a tolerance needs what stands before it; absdelta is digital
  A('@ x=1;'),A('@(initial_step x=1;'),ev('cross()'),ev('cross(V(a),1,1n,1m,1,2)'),ev('timer()'),ev('absdelta(V(a))'),ev('initial_step(ac)'),ev('initial_step()') ,ev('initial_step','V(a)<+1;'),ev('initial_step','@(final_step) x=1;'),ev('initial_step','V(a):V(b)==1;'),ev('initial_step or'),ev('or initial_step'),A('#1 x=1;'),A('wait(x) y=1;'),A('@* x=1;'),A('->e;','event e;'),A('begin : k disable k; end'),A('if(cross(V(a))) x=1;'),ev('driver_update q'),A('disable nope;'),ev('timer(1n','x=1;'),A('forever x=1;'),ev('initial_step','forever x=1;'),ev('absdelta(,1)'),A('@(initial_step)'),ev('cross(V(a)-1,2)') if 0 else ev('posedge'))
# A.6.6-8
L('A.6.6',A('if(x) x=1; else if(y) x=2; else x=3;'),A('case(i) 1,2: x=1; 3: ; default x=2; endcase'),A('casex(i) 1: x=1; endcase casez(i) 2: x=1; default: ; endcase'),A('repeat(3) x=x+1; while(x<3) x=x+1; for(i=0;i<3;i=i+1) begin x=i; if(i==1) continue; if(i==2) break; end'),A('for(gv=0;gv<4;gv=gv+1) V(v[gv])<+gv;'),A('case(x) 1.5: x=1; endcase'),A('case(st) "a": x=1; endcase'))
X('A.6.6',A('if x x=1;'),A('if() x=1;'),A('else x=1;'),A('case(i) endcase'),A('case(i) 1 x=1; endcase'),A('case(i) default: x=1; default: x=2; endcase'),A('case(i) 1: x=1;'),A('repeat x=1;'),A('while() x=1;'),A('for(i=0;i<3) x=1;'),A('for(;;) x=1;'),A('for(i=0,j=0;i<3;i=i+1) x=1;'),A('do x=1; while(x);'),A('break;'),A('continue;'),A('return;'),A('return 1;'),A('while(x) ;') ,A('repeat(2) ;'),A('for(integer z=0;z<2;z=z+1) x=1;'),A('if(1) x=1; else if x=2;'),A('foreach(ar[k]) x=1;'),A('unique case(i) 1:x=1; endcase'))
L('A.6.9',A('$strobe; $strobe(); $strobe("a",,x); $strobe("%g",x);'),A('$display("%d",i); $finish; $finish(0); $stop;'),A('$discontinuity; $bound_step(1n);'))
X('A.6.9',A('strobe("a");'),A('$strobe("a"'),A('$strobe "a";'),A('$;'),A('$strobe("a") x=1;'))
L('A.6.10',A('V(a)<+1;'),A('V(a,b)<+1; I(ab)<+x; V(vv[0])<+1;') if 0 else A('V(a,b)<+1;'),A('I(ab)<+x;'),A('I(v[0],a)<+1; I(vv[1])<+2;'),A('potential(a)<+1;'),A('flow(ab)<+1;'),A('V(b):V(a)==0;'),A('V(b):I(ab)==1;'),A('I(b):ddt(V(a))==1;'),A('V(b):idt(V(a),0)==1;'),A('V(b): idtmod(V(a),0,1)==1;'),A('V(u.n)<+1;'),A('I(u.lb)<+1;'),A('I(u.branch(p,n))<+1;'))
X('A.6.10',A('V(a)<+;'),A('<+1;'),A('V()<+1;'),A('V(a,b,g)<+1;'),A('x<+1;'),A('V(a)+V(b)<+1;'),A('V(a)<+1'),A('V(b):V(a);'),A('V(b):V(a)=0;'),A('V(b):x==1;'),A('V(b):2*V(a)==1;'),A('V(b):V(a)==1==2;') if 0 else A('V(b):sin(V(a))==1;'),A('V(v)<+1;'),A('V(a.b)<+1;'),A('V(1)<+1;'),A('Q(a)<+1;'),A('I(<a>)<+1;'),A('V("a")<+1;'),A('V(a,)<+1;'),A('V(b):ddx(V(a),V(a))==0;'),A('V(b): V(a)-V(b)==0;'))
# A.8
E('A.8',['{i,j}','{2{i}}','x?1:2','-x','!x','~i','x**2','i%3','i<<2','i^~j','x==y','i===j','x&&y||!x','(x)','1.5e3','2.5k','1_000','8\'shff','\'d5','r','pa[1]','pa[i]','ar[i+1]','m2[1][i]','V(a)','V(a,b)','V(ab)','I(ab)','potential(ab)','flow(a,b)','V(v[1])','V(v[1],v[0])','a.potential.abstol','V(u.n)','I(u.lb)','V(u.lb)','sin(x)+pow(x,2)+hypot(x,y)','min(x,1)','analysis("ac","dc")','ddt(V(a))','ddt(V(a),1u)','ddt(V(a),Voltage)','ddx(I(ab),V(a))','idt(V(a))','idt(V(a),0,x>1,1u)','idtmod(V(a),0,1,0,1u)','absdelay(V(a),1n)','absdelay(V(a),x,2)','transition(x)','transition(x,1n,1n,1n,1u)','slew(V(a),1)','slew(V(a),1,-1)','last_crossing(V(a),1)','last_crossing(V(a))','limexp(x)','laplace_nd(V(a),\'{1},\'{1,2})','laplace_nd(V(a),pa,\'{1,2})','laplace_zp(V(a),,\'{-1,0})','laplace_np(V(a),pa[0:1],\'{-1,0},1u)','zi_nd(V(a),\'{1},\'{1,2},1u)','zi_nd(V(a),\'{1},\'{1,2},1u,1n,0)','ac_stim()','ac_stim("ac",1,0)','white_noise(1)','white_noise(1,"x")','flicker_noise(1,1,"x")','noise_table(\'{1,2,3,4})','noise_table(\'{1,2,3,4},"n")','$temperature','$vt','$vt(300)','$abstime','$simparam("gmin",1)','$mfactor','q','q?1:2','"a"=="b"','ln1p(x)+expm1(x)','x(* a *)+y' if 0 else 'x+(* a *)y','-(* a *)x','(1?2:3)','$clog2(8)','V(a)>1&&I(ab)<2','i[3:0]','i[0]','V(a)?1:0','{2{1\'b1}}'],
 ['&i','i>>>1','i<<<1','~|i','4\'b10x1','$realtime',  # 4.2.10, 7.3.2, 9.17: not in an analog block
  '{}','{i','{2{}}','x?1','x?:2','x y','*x','x**','x+*y','!','()','(x','x)','1.','.5','1.5.2','1e','1 k','2.5kk','2X','1k2','4b1','\'b','8\'q1','4\'b2','3\'o8','\'{1,2}','ar','m2[1]','ar[0:1]','V','V()','V(a','V(a,b,g)','V(ab,a)','V(x)','V(v)','V(a+b)','a','a.potential','a.potential.nope','a.V','sin()','sin(1,2)','pow(1)','nope(1)','ddt()','ddt(1,2,3)','ddx(I(ab))','ddx(I(ab),x)','idt()','transition()','slew()','laplace_nd(V(a))','laplace_nd(V(a),1,2)','laplace_xx(V(a),\'{1},\'{1})','zi_nd(V(a),\'{1},\'{1,2})','analysis()','analysis(ac)','limexp()','limexp(1,2)','white_noise()','flicker_noise(1)','noise_table()','absdelay(V(a))','last_crossing()','$','$nosuch(',"x=1",'x<=>y','x++','i<<<<1','ab','leaf','u','u.nope','x%','x~y','x!y','i&&&j','last_crossing(V(a),1,2)','m2[0][0][0]','x[1]','inf','ln(1,2)','V(<a>)','I(<b>)'])

def main():
    vamsc = os.path.abspath(sys.argv[1])
    bad = 0
    with tempfile.TemporaryDirectory() as d:
        f = os.path.join(d, "form.vams")
        for k, (production, legal, src) in enumerate(T):
            with open(f, "w") as o:
                o.write('`include "disciplines.vams"\n' + src + "\n")
            p = subprocess.run([vamsc, "-j1", "-w", f, "--run", "--stop-after=elab", "--color=never"], capture_output=True, text=True)
            if p.returncode not in (0, 1) or (p.returncode == 0) != legal:
                bad += 1
                error = re.search(r"^error.*", p.stderr, re.M)
                print(f"{production}: {'legal, refused' if legal else 'illegal, accepted'} (exit {p.returncode}): {src}\n    {error.group(0) if error else ''}")
    print(f"grammar forms: {len(T)}, {bad} unexpected")
    sys.exit(1 if bad else 0)

main()
