//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005 clause 3: numbers, strings, escaped names.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
// clause 3
`define C(n, f, e, w) begin $sformat(s, f, e); if (s !== w) begin $display("BAD %0s got=%0s want=%0s", n, s, w); bad=bad+1; end else good=good+1; end
`timescale 1ns/1ns
module t; reg [8*200:1] s; integer good, bad; reg [7:0] a; reg [31:0] w; real r; reg [8*8:1] st; reg [39:0] q;
wire \a+b ; wire \w[3] ; reg \bus+index ; reg abc$; reg _x$1; reg A; 
integer i; reg [1:0] two;
initial begin good=0; bad=0; \bus+index =1; A=1; abc$ =0;
 `C("us","%0d", 27_195_000,"27195000") `C("us2","%h", 16'b0011_0101_0001_1111,"351f") `C("us3","%h", 32 'h 12ab_f001,"12abf001")
 `C("sz sp","%0d", 5 'D 3,"3") `C("4'shf","%0d", 4 'shf,"-1") `C("neg","%0d", -4 'sd15,"1") `C("tern","%b", 16'sd?,"zzzzzzzzzzzzzzzz") `C("hz","%h", 16'hz,"zzzz") `C("hx","%b", 12'hx,"xxxxxxxxxxxx")
 `C("12'h3x","%b", 12'h3x,"00000011xxxx") `C("trunc","%b", 3'b11010,"010") `C("dx","%b",8'dx,"xxxxxxxx") `C("dz_","%b",8'dZ_,"zzzzzzzz") `C("o","%b", 9'o7x?,"111xxxzzz")
 a = 'h 837FF; `C("a","%h", a,"ff") w='h837FF; `C("w","%h",w,"000837ff") `C("unsd","%0d", 'd4294967295+0,"4294967295")
 r=1.2E12; `C("r1","%0.0f", r,"1200000000000") r=1.30e-2; `C("r2","%0.3f",r,"0.013") r=1.5e-1_0; `C("r_","%0.2f",r*1e10,"1.50")
 r=29E-2; `C("r3","%0.2f",r,"0.29") r=23E10; `C("r4","%0.0f",r,"230000000000") r=0.1e-0; `C("r5","%g",r,"0.1")
 st="a\tb"; `C("tab","%h", st,"0000000000610962") st="\101\x"; `C("oct","%s", st,"      Ax") st="\\\""; `C("esc","%0s", st,"\\\"") st="123456789"; `C("long","%s",st,"23456789") `C("empty","%b","","00000000") `C("emptylen","%0d", {"",8'd1},"1") q="\1234"; `C("octal","%h", q,"0000005334")
 $display("%0d good %0d bad", good,bad); end
endmodule
