//@ args: --run --std=1364-2005 tests/run/keywords_lib/first.lv
// IEEE 1364-2005 19.11: a `begin_keywords holds across source files until its `end_keywords; one
// that is still open at the end of the compilation held to there.
module second;   // the set of first.lv
  reg generate, localparam;
  initial #1 begin generate = 1; localparam = 0; $display("second %b %b", generate, localparam); end
endmodule
`end_keywords
module third;    // the set of the run again
  localparam P = 3;
  generate if (P == 3) begin : g initial #2 $display("third %0d", P); end endgenerate
endmodule
`begin_keywords "1364-1995"
module fourth;
  reg uwire;
  initial #3 begin uwire = 1; $display("fourth %b", uwire); end
endmodule
