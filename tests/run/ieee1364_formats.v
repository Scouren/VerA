//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 17.1 to 17.3, 17.7, 17.8: formats, $sformat and $swrite, $timeformat, conversions.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define S(n, w) if (s !== w) begin $display("BAD %0s got=[%0s] want=[%0s]", n, s, w); bad=bad+1; end else good=good+1;
`timescale 1ns/10ps
module t; reg [8*200:1] s; integer good, bad, i; reg [7:0] a; reg signed [7:0] sa; reg [31:0] w; real r; reg [8*8:1] st; reg [39:0] q; time tm; reg [64:0] u; wire n; reg [2:0] th; reg [4:0] f5; reg [0:0] one;
 wire [7:0] nn; sub inst();
initial begin good=0; bad=0; a=8'h0a; sa=-5; w=32'hdeadbeef; r=3.14159; st="hi"; th=5; f5=5'b1xz01; one=1;
 $sformat(s,"%h|%H|%0h",a,a,a); `S("h","0a|0a|a")
 $sformat(s,"%d|%0d|%5d|%1d",a,a,a,a); `S("d"," 10|10|   10|10")
 $sformat(s,"%d|%0d|%6d",sa,sa,sa); `S("sd","  -5|-5|    -5")
 $sformat(s,"%b|%0b|%o|%0o",a,a,a,a); `S("b","00001010|1010|012|12")
 $sformat(s,"%d|%d",w,32'shffffffff); `S("dw","3735928559|         -1")
 $sformat(s,"%h|%o|%b|%d",f5,f5,f5,f5); `S("fx","1X|XZ|1xz01| X") 
 $sformat(s,"%s|%0s",st,st); `S("s","      hi|hi")
 $sformat(s,"%c%c",65,"B"); `S("c","AB")
 $sformat(s,"%e|%f|%g|%E|%G",r,r,r,r,1e-10); `S("e","3.141590e+00|3.141590|3.14159|3.141590E+00|1E-10")
 $sformat(s,"%8.2f|%-8.2f|%08.2f|%.0f|%10.3e",r,r,r,r,r); `S("fw","    3.14|3.14    |00003.14|3| 3.142e+00")
 $sformat(s,"%d|%h",r,r); `S("rd","                   3|0000000000000003") 
 $sformat(s,"%m"); `S("m","t") $sformat(s,"%%|%0d%%",5); `S("pct","%|5%")
 $sformat(s,"%t|%0t",$time,$time); `S("t","                   0|0") 
 $sformat(s,"%d",$time); `S("tmd","                   0")
 $sformat(s,"%h",65'h1ffffffffffffffff); `S("h65","1ffffffffffffffff") $sformat(s,"%o",one); `S("o1","1") $sformat(s,"%d",one); `S("d1","1") $sformat(s,"%d",th); `S("d3","5")
 $sformat(s,"%h",4'bz); `S("hz","z") $sformat(s,"%h",8'bz1z1zzzz); `S("hZ","Zz") $sformat(s,"%d",8'bz1); `S("dZ","  Z")  $sformat(s,"%0d",8'bx); `S("dx","x")
 $sformat(s,"%v",n); `S("v","HiZ") $sformat(s, "%0h", 0); `S("0h","0") $sformat(s,"%0b",8'b0); `S("0b","0") $sformat(s,"%0s",""); `S("es","")
   $sformat(s,"%06d|",a); `S("z6","000010|")
 $swrite(s,a," ",a); `S("sw"," 10  10") $swriteh(s,a,,a); `S("swh","0a 0a") $swriteb(s,th); `S("swb","101") $swriteo(s,a); `S("swo","012") $swrite(s,"%d x",a,"%h",a); `S("swx"," 10 x0a") $swrite(s,r); `S("swr","3.14159") $swrite(s,-1); `S("swn","         -1")  $swrite(s,1.0); `S("sw1","1") $swrite(s,0.1+0.2); `S("sw3","0.3") $swrite(s,1e100); `S("swe","1e+100") $swrite(s, 123456789.0); `S("swg","1.23457e+08")
 $timeformat(-9,2," ns",10); $sformat(s,"%t|%0t",12.345,1.5); `S("tf","  12.35 ns|1.50 ns") $timeformat(-12,0," ps",0); $sformat(s,"%t",1.5); `S("tf2","1500 ps") $timeformat(-6,3,"us",12); $sformat(s,"%t",1500); `S("tf3","     1.500us") #1.26 $sformat(s,"%t",$realtime); `S("tf4","     0.001us") $sformat(s,"%0d %g",$time,$realtime); `S("tms","1 1.26")
 $timeformat(-9,2," ns",10); inst.go;
 st="%d"; $sformat(s,st,5); `S("varfmt","          5") $sformat(s,"%d"," "); `S("strd"," 32") $sformat(s,"%h","ab"); `S("strh","6162") $sformat(s,"%s",32'h41004200); `S("nuls",{"A"," ","B"," "}) 
 $sformat(s,"\\ \" \t \101"); `S("esc",{"\\ \"",8'd32,8'd9,8'd32,"A"}) $sformat(s, "%x", 8'hab); `S("%x","ab")
 // conv funcs
 `define V(n,e,w) if ((e)!==(w)) begin $display("BAD %0s got=%h want=%h",n,e,w); bad=bad+1; end else good=good+1;
 `V("rtoi",$rtoi(-3.9),-3) `V("itor",$itor(5)==5.0,1'b1) `V("rtb",$realtobits(1.0),64'h3ff0000000000000) `V("btr",$bitstoreal(64'hc000000000000000)==-2.0,1'b1) `V("sgn",$signed(4'hf)<0,1'b1) `V("clog",$clog2(1000),10) `V("clog0",$clog2(0),0) `V("clog1",$clog2(1),0) `V("clogu",$clog2(33'h100000001),33)
 $display("%0d good %0d bad",good,bad); $finish(0); end endmodule
`timescale 1us/1ns
module sub; task go; begin $sformat(t.s,"%t %m",2.5); if (t.s !== "2500.00 ns t.inst.go") $display("BAD m %0s",t.s); $display("%0t %t", $time, $realtime); $printtimescale; $printtimescale(t); end endtask endmodule
