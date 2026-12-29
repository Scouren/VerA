# A `line directive (IEEE 1364-2005 19.7) holds for the text it is in: none of an earlier version
# of the file is left when the text changes.
#@ args: -x verilog-a --dump=consts
=== file main.va
module m;
`line 100 "x.va" 0
parameter integer p = `__LINE__;
endmodule
=== build
errors: 0
output: 100
=== file main.va
// one more line
// and another
module m;
`line 500 "x.va" 0
parameter integer p = `__LINE__;
endmodule
=== build
errors: 0
output: 500
=== file main.va
module m;
// none at all
parameter integer p = `__LINE__;
endmodule
=== build
errors: 0
output: 3
