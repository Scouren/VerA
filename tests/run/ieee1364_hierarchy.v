//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clause 12: parameter types and overrides, defparam, port expressions, arrays of
// instances, size mismatches at ports.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%0d want=%0d (%b)", n, e, w, e); top.bad=top.bad+1; end else top.good=top.good+1;
// params: typing by override, ranges, defparam vs #, chains, unary types
module p1; parameter A = 8'hff; parameter signed [3:0] B = 15; parameter C = -1; parameter D = A+1; parameter [7:0] F = -1; parameter G = "ab"; parameter integer I = 3.7; parameter real R = 1; parameter Z = 1.5;  endmodule
module p2 #(parameter W=4, parameter [W-1:0] V = {W{1'b1}}) (output [W-1:0] o); assign o = V; localparam N = W*2; wire [N-1:0] q; endmodule
module leaf #(parameter X=1)(); integer who; initial who=X; endmodule
module mid #(parameter Y=2)(); leaf #(Y+1) a(); leaf b(); defparam b.X=Y*10; generate if (Y>2) begin:big leaf #(100) c(); end else begin:sml leaf #(200) c(); end endgenerate endmodule
module arr(input [3:0] i, output [3:0] o); assign o = ~i; endmodule
module ports({a,b}, .c(d[2:1]), .e(), f); input [1:0] a; input b; output [2:0] d; assign d={a,b}; output f; assign f=^{a,b}; endmodule
module io(inout [3:0] p, input en, input [3:0] v); assign p = en ? v : 4'bz; endmodule
module nm; integer x; initial x=5; task inc; begin x=x+1; top.cnt=top.cnt+1; end endtask function integer getx(input d); getx=x; endfunction begin:n1 end endmodule
module top; integer good,bad,cnt; initial begin good=0;bad=0;cnt=0; end
 p1 a(); p1 #(3.5) b(); p1 #(.A(4'sd7),.B(20),.C(5'h1f),.F(300),.I(2.5),.R(7)) c(); defparam d.A=-1; p1 #(9) d(); p1 #(.Z(3)) e2();
 wire [7:0] o1; p2 #(8,8'h5a) x1(o1); wire [2:0] o2; p2 #(.W(3)) x2(o2);
 mid m1(); mid #(5) m2(); defparam m3.Y=7; mid m3(); defparam m1.a.X=55;
 wire [15:0] ao; reg [15:0] ai; arr ar[3:0](ai,ao); wire [15:0] ao2; arr ar2[0:3](ai[3:0],ao2);
 wire [1:0] pc; wire pf; reg [2:0] pi; ports pp(pi,pc,,pf);
 wire [7:0] bus; reg [1:0] en; io i0(bus[3:0],en[0],4'h5), i1(bus[7:4],en[1],4'ha), i2({bus[0],bus[1],bus[2],bus[3]},1'b0,4'h0);
 nm h(); wire [3:0] trunc; reg [7:0] big; arr wid(.i(big),.o(trunc)); wire [7:0] ext; arr wid2(.i(4'h0),.o(ext)); wire signed [7:0] sx; reg signed [1:0] ss; pass sp(ss, sx);
 genvar g; generate for(g=0;g<3;g=g+1) begin:gg wire [g:0] v; assign v={g+1{1'b1}}; if(g==1) begin:one localparam K=g*5; end end endgenerate
 initial begin #1; `E("A",a.A,8'hff) `E("Bs",a.B,-4'sd1) `E("D",a.D,32'd256) `E("F",a.F,8'hff) `E("Iint",a.I,32'sd4) `E("Greal",$rtoi(b.A*2),7) `E("cA",c.A,4'sd7) `E("cAneg",$signed(c.A)<0,1'b0) `E("cB",c.B,4'sd4) `E("cC",c.C,5'h1f) `E("cF",c.F,8'd44) `E("cI",c.I,32'sd3) `E("cR",c.R==7.0,1'b1) `E("dA",d.A,-1) `E("dD",d.D,0) `E("e2",e2.Z,3)
  `E("o1",o1,8'h5a) `E("o2",o2,3'h7) `E("m1a",m1.a.who,55) `E("m1b",m1.b.who,20) `E("m1s",m1.sml.c.who,200) `E("m2a",m2.a.who,6) `E("m2b",m2.b.who,50) `E("m2c",m2.big.c.who,100) `E("m3a",m3.a.who,8) `E("m3c",m3.big.c.who,100)
  ai=16'h1234; #1 `E("ao",ao,16'hedcb) `E("ao2",ao2,16'hbbbb) pi=3'b110; #1 `E("pc",pc,2'b11) `E("pf",pf,1'b0)
  en=2'b01; #1 `E("bus",bus,8'bzzzz0101) en=2'b10; #1 `E("bus2",bus,8'b1010zzzz) h.inc; h.inc; `E("inc",h.getx(0),7) `E("cnt",cnt,2)
  big=8'hf5; #1 `E("trunc",trunc,4'ha) `E("ext",ext,8'h0f) ss=-1; #1 `E("sx",sx,8'sb11111111) `E("gv",gg[2].v,3'b111) `E("gK",gg[1].one.K,5)
  $display("%0d good %0d bad",good,bad); end endmodule
module pass(input signed [7:0] i, output signed [7:0] o); assign o=i; endmodule
