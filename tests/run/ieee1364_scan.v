//@ args: --run --std=1364-2005 -w +N=7 +M=-9999999999 +X=x +B=12q
// IEEE 1364-2005 17.2.4.3, 17.2.8, 17.10.2: what a field of $sscanf and $value$plusargs is, and when $feof is true.
// Every line of the bench compares with what the clause gives; the golden is `N good 0 bad`.
`define E(n, e, w) if ((e) !== (w)) begin $display("BAD %0s got=%0d want=%0d (%h)", n, e, w, e); bad = bad + 1; end else good = good + 1;
module t;
  integer good, bad, f, i, k;
  real r;
  reg [8*8:1] s;
  reg [31:0] w;
  reg signed [63:0] q;
  initial begin
    good = 0; bad = 0;
    // a decimal number keeps its value in a target of any type and width
    i = $sscanf("7", "%d", r); `E("real", r == 7.0, 1'b1)
    i = $sscanf("-7", "%d", r); `E("negative real", r == -7.0, 1'b1)
    i = $sscanf("3000000000", "%d", r); `E("large real", r == 3.0e9, 1'b1)
    i = $sscanf("-9999999999", "%d", q); `E("64 bits", q, -64'sd9999999999)
    i = $sscanf("9999999999", "%d", q); `E("64 bits, positive", q, 64'sd9999999999)
    i = $value$plusargs("N=%d", r); `E("plusarg real", r == 7.0, 1'b1)
    i = $value$plusargs("M=%d", q); `E("plusarg 64 bits", q, -64'sd9999999999)
    i = $value$plusargs("X=%d", w); `E("plusarg x", w, 32'hxxxxxxxx)
    i = $value$plusargs("B=%d", w); `E("plusarg no number", w, 32'hxxxxxxxx)
    // digits, or a single x or z: not both
    i = $sscanf("12x3", "%d%s", w, s); `E("x ends digits", i, 2) `E("before x", w, 12) `E("after digits", s, "x3")
    i = $sscanf("xz", "%d%d", w, q); `E("one x", i, 2) `E("x", w, 32'hxxxxxxxx) `E("z", q, 64'hzzzzzzzzzzzzzzzz)
    // the sign and `_` are characters of the field
    i = $sscanf("1_2_3", "%3d%d", w, k); `E("width", i, 2) `E("three characters", w, 12) `E("the rest", k, 3)
    i = $sscanf("-12", "%2d%d", k, w); `E("sign in the width", k, -1) `E("after it", w, 2)
    i = $sscanf("e5", "%f%s", r, s); `E("no digits before the exponent", i, 0)
    // $feof: a read has met the end, not only the last character
    f = $fopen("eof.txt", "w"); $fwrite(f, "ab\nc"); $fclose(f);
    f = $fopen("eof.txt", "r"); `E("nothing read", $feof(f), 0)
    i = $fgets(s, f); `E("line", $feof(f), 0)
    i = $fgetc(f); `E("last character", i, "c") `E("end not met", $feof(f), 0)
    i = $fgetc(f); `E("end", i, -1) `E("end met", $feof(f) != 0, 1'b1)
    i = $rewind(f); `E("rewound", $feof(f), 0)
    i = $fgets(s, f); i = $fgets(s, f); `E("line without its end", i, 1) `E("met the end", $feof(f) != 0, 1'b1)
    $fclose(f);
    $display("%0d good %0d bad", good, bad);
  end
endmodule
