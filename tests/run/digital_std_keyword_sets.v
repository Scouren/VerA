//@ check: ui
//@ args: -x verilog --std=1364-2001 --run
// --std=1364-2001: a tool for that standard has no 1364-2005 keyword set (19.11),
// and `uwire` (new in 2005) is an identifier by default.
`begin_keywords "1364-2005" //~ ERROR VA0111
module std_keyword_sets;
endmodule
`end_keywords
module m2;
  wire uwire;
endmodule
