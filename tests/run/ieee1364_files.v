//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 17.2: files, $fscanf, $fread, $readmem.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%0d want=%0d (%h)", n, e, w, e); bad=bad+1; end else good=good+1;
module t; integer good,bad,f,g,i,c,m,m2; reg [8*20:1] s,s2; reg [7:0] a,b; reg [31:0] w; real r; reg [7:0] mem[0:7]; reg [7:0] mr[7:0]; reg [15:0] m16[0:3]; reg [639:0] e; time tm; reg [3:0] x4; reg signed [15:0] sg;
initial begin good=0;bad=0;
 f=$fopen("a.txt","w"); `E("fdbit",f[31],1'b1) $fdisplay(f,"hello %0d",42); $fwrite(f,"abc\n12 0x1f -7 3.5e1\nzx01 101\nlast"); $fclose(f);
 f=$fopen("a.txt","r"); i=$fgets(s,f); `E("gets",i,9) `E("getsv",s,"hello 42\n") c=$fgetc(f); `E("getc",c,"a") i=$ungetc("Q",f); `E("ung",i,0) c=$fgetc(f); `E("ung2",c,"Q") i=$ftell(f); `E("tell",i,10)
 i=$fgets(s,f); `E("bc",s,"bc\n") i=$fscanf(f,"%d 0x%h %d %f",a,b,i,r); `E("scan",a,8'd12) `E("scanh",b,8'h1f) `E("scanr",$rtoi(r),35) 
 i=$fscanf(f,"%b %b",x4,a); `E("scanb",i,2) `E("scanb1",x4,4'bzx01) `E("scanb2",a,8'b101) i=$fscanf(f," %s",s); `E("last",s,"last") `E("eof",$feof(f)!=0,1'b1) i=$fgetc(f); `E("eofc",i,-1) i=$feof(f); `E("eof1",i!=0,1'b1) i=$fgets(s,f); `E("gets0",i,0)
 i=$rewind(f); `E("rew",i,0) i=$fseek(f,-4,2); `E("sk",i,0) i=$fgets(s,f); `E("skl",s,"last") i=$fseek(f,2,0); i=$fseek(f,1,1); c=$fgetc(f); `E("sk1",c,"l") i=$fseek(f,-1,0); `E("skbad",i,-1) $fclose(f);
 i=$fopen("nosuch/x","r"); `E("fail",i,0) i=$ferror(0,e); i=$sscanf("12 34","%d%d",a,b); `E("ss",i,2) `E("ssb",b,8'd34) i=$sscanf("abc","%d",a); `E("ss0",i,0) i=$sscanf("","%d",a); `E("sse",i,-1) i=$sscanf("7,8","%d,%d",a,b); `E("ssc",i,2) i=$sscanf("ab12","%2s%d",s,a); `E("ssw",i,2) `E("sswv",s,"ab") i=$sscanf("12345","%3d%d",w,a); `E("ssw3",w,123) i=$sscanf("5 6 7","%d %*d %d",a,b); `E("ssstar",i,2) `E("ssstarb",b,8'd7)
 i=$sscanf("x","%c",a); `E("ssc",a,"x") i=$sscanf("1_000","%d",w); `E("ss_",w,1000) i=$sscanf("-5","%d",sg); `E("ssn",sg,-16'sd5) i=$sscanf("1z","%h",a); `E("ssz",a,8'h1z) i=$sscanf("17","%o",a); `E("sso",a,8'o17) i=$sscanf("50%","%d%%",a); `E("ss%",i,1) i=$sscanf("t.m","%m",s); i=$sscanf("1.5e3 x","%g %s",r,s); `E("ssg",$rtoi(r),1500) i=$sscanf(" x"," %d",a); `E("ssf",i,1) i=$sscanf("x","%d",a); i=$sscanf("?","%b",x4); 
 m=$fopen("m1.txt"); `E("mcd",m&(m-1),0) `E("mcd1",m!=1&&m!=0,1'b1) m2=$fopen("m2.txt"); $fdisplay(m|m2,"both"); $fwriteh(m,8'hab,,8'h1); $fdisplayb(m); $fclose(m); $fclose(m2); f=$fopen("m1.txt","r"); i=$fgets(s,f); `E("both",s,"both\n") i=$fgets(s,f); `E("fwh",s,"ab 01\n") $fclose(f);
 f=$fopen("a.txt","a"); $fwrite(f,"+"); $fflush(f); $fflush; $fclose(f); f=$fopen("a.txt","r+"); i=$fseek(f,0,2); `E("app",$ftell(f),44) $fclose(f);
 f=$fopen("b.bin","wb"); $fwrite(f,"%u",32'h01020304); $fwrite(f,"%c%c",8'h0a,8'hff); $fwrite(f,"%z",4'b1x0z); $fclose(f); f=$fopen("b.bin","rb"); i=$fread(w,f); `E("fr",i,4) `E("frv",w,32'h04030201) i=$fread(mem,f,2,2); `E("frm",i,2) `E("frm2",mem[2],8'h0a) `E("frm3",mem[3],8'hff) i=$fscanf(f,"%z",x4); `E("frz",x4,4'b1x0z) $fclose(f);
 f=$fopen("b.bin","r"); i=$fread(m16,f); `E("fr16",i,8) `E("fr16v",m16[0],16'h0403) `E("f162",m16[2],16'h0aff) $fclose(f); f=$fopen("b.bin","r"); i=$fread(mr,f); `E("frr",mr[0],8'h04) $fclose(f);
 f=$fopen("mem.h","w"); $fdisplay(f,"// c\n01 0_2 /* x */ 3x\n@5 AA zz\n@7\nff"); $fclose(f); for(i=0;i<8;i=i+1) mem[i]=8'h77; $readmemh("mem.h",mem); `E("rm0",mem[0],8'h01) `E("rm1",mem[1],8'h02) `E("rm2",mem[2],8'h3x) `E("rm3",mem[3],8'h77) `E("rm5",mem[5],8'haa) `E("rm6",mem[6],8'hzz) `E("rm7",mem[7],8'hff)
 f=$fopen("mem.b","w"); $fdisplay(f,"1 10 11 100"); $fclose(f); $readmemb("mem.b",mem,4,1); `E("rb4",mem[4],8'd1) `E("rb1",mem[1],8'd4) $readmemb("mem.b",mr,2); `E("rmr2",mr[2],8'd1) `E("rmr5",mr[5],8'd4) $readmemb("mem.b",mr); `E("rmr0",mr[0],8'd1) $readmemh("mem.b",m16); `E("r16",m16[3],16'h100)
 // a file that ends in the middle of a word: what came fills it from the top, the rest stays (17.2.4.4)
 f=$fopen("s.bin","wb"); $fwrite(f,"abc"); $fclose(f); f=$fopen("s.bin","rb"); i=$fgetc(f); w=32'h12345678; i=$fread(w,f); `E("frs",i,2) `E("frsv",w,32'h62635678) i=$fread(w,f); `E("fre",i,0) `E("frev",w,32'h62635678) $fclose(f);
 for(i=0;i<4;i=i+1) m16[i]=16'hffff; f=$fopen("s.bin","rb"); i=$fread(m16,f); `E("frms",i,3) `E("frm0",m16[0],16'h6162) `E("frm1",m16[1],16'h63ff) `E("frm2",m16[2],16'hffff) $fclose(f);
 // numbers that are none: `_` first (3.5.1), an exponent without digits; %t in the smallest precision of all, 1 s here (Table 17-11)
 a=7; i=$sscanf("_01","%b",a); `E("und",i,0) i=$sscanf("0_1","%b",a); `E("undi",a,8'd1) r=1.0; i=$sscanf("2.ea","%f",r); `E("exp",i,0) i=$sscanf("2.e1","%f",r); `E("exp1",$rtoi(r),20) i=$sscanf("42","%t",r); `E("time",$rtoi(r),42) i=$sscanf("?","%d",a); `E("qm",a,8'hz)
 $display("%0d good %0d bad",good,bad); end endmodule
