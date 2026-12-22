//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clause 5: every operator with x and z, sizes and signs by context, selects out of
// range and with x indices, arithmetic wider than 64 bits, conversions with real (4.8).
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define C(n, f, e, w) begin $sformat(s, f, e); if (s !== w) begin $display("BAD %0s got=%0s want=%0s", n, s, w); bad=bad+1; end else good=good+1; end
module t; reg [8*80:1] s; integer good, bad;
reg [3:0] a; reg signed [3:0] sa, sb; reg [7:0] r; reg signed [7:0] sr; reg [64:0] w; reg x;
reg [7:0] v; reg [0:7] u; integer i; reg [7:0] mem[3:10]; reg [2:0] idx; time tm; real rr;
reg [127:0] big; reg signed [127:0] sbig; reg signed [64:0] s65;
wire [7:0] wv = v;
parameter P = 3; parameter signed [3:0] SP = -1; 
initial begin good=0; bad=0;
 a=4'b1x0z; sa=-4; sb=3;
 `C("and","%b", a & 4'b0011, "000x") `C("or","%b", a | 4'b0011, "1x11") `C("xor","%b", a ^ 4'b1111,"0x1x")
 `C("not","%b", ~a,"0x1x") `C("xnor","%b", a ~^ 4'b1111,"1x0x") `C("add","%b", a+1,{32{"x"}})
 `C("neg","%b", -a,"xxxx") `C("plus","%b", +a,"1x0z")
 `C("redand","%b", &4'b1x11,"x") `C("redand0","%b", &4'b0x11,"0") `C("redor","%b", |4'b0x00,"x") `C("redor1","%b", |4'b1xz0,"1")
 `C("rednand","%b", ~&4'b1z11,"x") `C("redxor","%b", ^4'b1x11,"x") `C("rednor", "%b", ~|4'b0z00,"x")
 `C("eq","%b", 4'b1x00==4'b0x00,"0") `C("eqx","%b", 4'b1x00==4'b1x00,"x") `C("ceq","%b", 4'b1x00===4'b1x00,"1") `C("neqx","%b", 4'b1x00!=4'b0x00,"1")
 `C("lt","%b", 4'b1x00<4'b0001,"x") `C("land","%b", 4'b0x00&&1'b0,"0") `C("lor","%b", 4'b0x00||1'b1,"1") `C("lnot","%b", !4'bx000,"x") `C("lnot1","%b", !4'bx100,"0")
 `C("shl","%b", 4'b1x0z<<1,"x0z0") `C("shrx","%b", 4'b1100>>1'bx,"xxxx") `C("sar","%b", $signed(4'bx100)>>>1,"xx10") `C("sarz","%b", $signed(4'bz100)>>>2,"zzz1")
 `C("sdiv","%0d", -7/2,"-3") `C("smod","%0d", -7%2,"-1") `C("smod2","%0d", 7%-2,"1") `C("udiv","%0d", -7/2'd2, "2147483644") `C("div0","%b", 4'd3/4'd0,"xxxx") `C("mod0","%b", 4'd3%4'd0,"xxxx")
 `C("pow","%0d", 2**10,"1024") `C("powneg","%0d", 2**-1,"0") `C("powneg1","%0d", (-1)**-3,"-1") `C("powneg2","%0d", (-1)**-2,"1") `C("pow0neg","%b", 8'sd0**-1,"xxxxxxxx") `C("pow00","%0d",0**0,"1")
 `C("powreal","%0d", $rtoi(2.0**0.5*1000),"1414") `C("pow1","%0d", 1**-5,"1")
 r = sa; `C("sext","%b", r,"11111100") r = sa+4'd0; `C("mix","%b", r,"00001100") r = {sa}; `C("concat","%b", r,"00001100") r = sa[3:0]; `C("ps","%b", r,"00001100")
 sr = sa; `C("s","%0d", sr,"-4")
 `C("cmpmix","%b", sa < 4'd3,"0") `C("cmps","%b", sa < sb,"1") `C("cmpint","%b", sa < 0,"1") `C("cmpu","%b", sa < 1'b1,"0")
 r = sa >>> 1; `C("sar2","%b", r,"11111110") r = (sa >>> 1) + 1'b0; `C("sar3","%b", r,"00000110") r = $unsigned(sa)>>>1; `C("sar4","%b",r,"00000110")
 r = 4'hf + 4'h1; `C("ctx","%h", r,"10") r = {4'hf + 4'h1}; `C("ctx2","%h", r,"00") r = (4'hf+4'h1)>>1; `C("ctx3","%h",r,"08")
 `C("ternx","%b", 1'bx ? 4'b1100 : 4'b1010,"1xx0") `C("ternz","%b", 1'bx ? 4'bzz00 : 4'bzx00,"xx00") `C("ternxr","%f", 1'bx ? 1.5 : 2.5,"0.000000")
 `C("terns","%0d", 1 ? -4'sd1 : 4'sd1,"-1") `C("ternu","%0d", 1 ? -4'sd1 : 4'd1,"15") 
 v=8'b10110010; u=8'b10110010; `C("oob","%b", v[8],"x") `C("oobneg","%b", v[-1],"x") idx=3'bx; `C("ix","%b", v[idx],"x")
 `C("ipu","%b", v[2+:4],"1100") `C("ipd","%b", v[5-:4],"1100") `C("ipuU","%b", u[2+:4],"1100") `C("ipdU","%b", u[5-:4],"1100") `C("ipoob","%b", v[6+:4],"xx10") `C("ipneg","%b", v[1-:4],"10xx")
 i=-2; `C("ipm","%b", v[i+:4],"10xx") `C("psoob","%b", v[9:6],"xx10")
 v=0; v[6+:4]=4'hf; `C("wrpart","%b", v,"11000000") v=0; v[i+:4]=4'hf; `C("wrneg","%b", v,"00000011") v=0; v[idx]=1; `C("wrx","%b", v,"00000000") v[idx+:2]=3; `C("wrxp","%b", v,"00000000")
 mem[3]=8'h33; mem[2]=8'h22; mem[11]=8'h11; `C("mem","%h", mem[3],"33") `C("memo","%h", mem[2],"xx") `C("memx","%h", mem[idx],"xx") `C("membit","%b", mem[3][5:4],"11")
 
 r=300; `C("trunc","%0d", r,"44") i = 'hffff_ffff; `C("int","%0d", i,"-1") w = 'hx; `C("xfill","%b", w[64:60],"xxxxx") w=-1; `C("sxl","%b", w[64],"1") w='d1<<40; `C("shc","%h", w,"00000010000000000")
 big = 128'hffffffffffffffffffffffffffffffff; `C("bigadd","%h", big+128'd2,"00000000000000000000000000000001") `C("bigmul","%h", big*big,"00000000000000000000000000000001")
 `C("bigdiv","%h", big/128'h100000001,"00000000ffffffff00000000ffffffff") `C("bigmod","%0d", 128'd1000000000000000000000000000007 % 128'd10000000000000,"7") `C("bigdec","%0d", big,"340282366920938463463374607431768211455")
 sbig=-128'sd5; `C("sbigdiv","%0d", sbig/2,"-2") `C("sbigmod","%0d", sbig%3,"-2") `C("sbigcmp","%b", sbig<0,"1") `C("sbig>>>","%0d", sbig>>>1,"-3") `C("bigpow","%0d", 128'd3**70, "2503155504993241601315571986085849")
 s65 = -1; `C("s65","%0d", s65,"-1") `C("s65m","%0d", s65*s65,"1") 
 rr = -2.5; i = rr; `C("rrnd","%0d", i,"-3") i = 2.5; `C("rrnd2","%0d", i,"3") i=$rtoi(2.9); `C("rtoi","%0d", i,"2") r = -1.0; `C("rneg","%0d", r,"255")
 `C("realeq","%b", 1.0==1,"1") rr=8'hff; `C("rru","%0.1f", rr,"255.0") rr=8'shff; `C("rrs","%0.1f", rr,"-1.0") rr=4'b1x01; `C("rrx","%0.1f",rr,"9.0")
 rr = 1/2; `C("intdiv","%0.1f", rr,"0.0") rr=1/2.0; `C("rdiv","%0.1f", rr,"0.5")
 `C("SP","%0d", SP,"-1") `C("SP2","%0d", SP+0,"-1") `C("slit","%0d", 4'sb1111,"-1") `C("neglit","%0d", -8'd6/3,"1431655763") 
 `C("intlit","%0d", -12/3,"-4") `C("sdlit","%0d", -'d12/3,"1431655761") `C("sd12","%0d", -'sd12/3,"-4") `C("-4'sd12","%0d", -4'sd12/3,"1")
 `C("repl","%b", {3{2'b1x}},"1x1x1x") `C("repl2","%b", {2{a,1'b0}},"1x0z01x0z0") `C("str","%0s", {"ab","cd"},"abcd") `C("strcmp","%b", "ab"<"b","0")
 `C("logiceqwid","%b", 4'b1111 == 8'b00001111,"1") `C("sgneq","%b", 4'sb1111 == 8'sb11111111,"1") `C("sgneq2","%b", 4'sb1111 == 8'b11111111,"0")
 `C("shctx","%h", (8'hff<<4)>>4, "0f") r=(8'hff<<4)>>4; w=(8'hff<<4)>>4; `C("shctx2","%0h", w, "ff") `C("shamtw","%b", 4'b0001<<4'd4,"0000") `C("shsgn","%b", 4'b1000>>-1,"0000")
 `C("unsz","%0d", $signed(4'hf),"-1") `C("unsz2","%0d", $unsigned(-4),"4294967292") `C("sm","%0d", 4'shf * 4'sh2,"-2") `C("szmin","%0d",  {1'b1, 2'b01}, "5")
 `C("xzdec","%0d", 4'bxxxx,"x") `C("xzdec1","%0d", 4'b1xxx,"X") `C("xzd2","%0d", 4'bzzzz,"z") `C("xzd3","%0d", 4'b1zzz,"Z") `C("xzhex","%h", 8'bxxxx1zzz,"xZ") `C("xoct","%o", 6'bxxx1x1,"xX") 
 `C("xh2","%h", 6'bxx0000,"x0") `C("decw","%d", 8'd5,"  5") `C("decsw","%d", 8'sd5,"   5") `C("dx","%d", 8'bx,"  x")
 $display("%0d good %0d bad", good, bad); end endmodule
