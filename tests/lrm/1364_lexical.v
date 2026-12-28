//@ check: cases
// IEEE 1364-2005 clauses 3 and 19: tokens, numbers, macros and directives. Every expected value follows from the clause, not from a run.
`define C(n,g,w) $display("%s ok=%0d got=%0h want=%0h", n, (g)===(w), (g), (w));

//= vertical_tab_in_comment_and_string ok
// A.9.2: comment_text ::= { Any_ASCII_character }; 3.6: a string is any characters between quotes on one line
module t; /* ab */ // cd
initial `C("vt",{"xy"},24'h780b79) endmodule

//= vertical_tab_between_tokens reject VA0001
// A.9.4: white_space ::= space | tab | newline | eof (3.2: and formfeed)
module t; initial$display("ok=1"); endmodule

//= system_name_starts_with_digit ok
// A.9.3: system_task_identifier ::= $[ a-zA-Z0-9_$ ]{ [ a-zA-Z0-9_$ ] }
module t; integer n; initial begin n = 1; if (n == 2) $1st_task(n); `C("n",n,1) end endmodule

//= timescale_then_source ok
`timescale 1ns / 1ps module t; initial begin #1.5 `C("t",$realtime == 1.5,1'b1) end endmodule

//= timescale_then_comment ok
`timescale 1ns / 1ps /* a comment that goes on
module nothing; */
module t; initial `C("t",1,1) endmodule

//= timescale_apart ok
// 19.8: the operands are separated by white space, and a comment is as good as a blank (3.3)
`timescale 100 /* hundred */ us // the unit
   / 1
   ns
module t; initial begin #1.00001 `C("t",$realtime == 1.00001,1'b1) end endmodule

//= timescale_then_junk reject VA0203
`timescale 1ns / 1ps junk
module t; initial $display("ok=1"); endmodule

//= timescale_bad_unit reject VA0102
`timescale 1ns / 1xs
module t; initial $display("ok=1"); endmodule

//= base_at_end_of_macro ok
// 19.3.1: the macro text ends with its line, so the `a` of `always` is no digit of the number
module t; reg [15:0] r; integer n;
`define HEX 'h
always @(r) n = 1;
initial begin r = 16`HEX beef; #1 `C("hex",r,16'b1011111011101111) `C("always",n,1) end endmodule

//= digits_of_a_number_apart ok
// 3.5.1: white space may stand between base and digits; macros may give size, base and digits (LRM 2.6.1)
`define HEX 'h
`define D0 0f
`define D1 1e3
`define D2 ?1
`define D3 a5
module t; initial begin
`C("0f",8`HEX`D0,8'd15) `C("1e3",16'h`D1,16'd483) `C("?1",4'b`D2,4'bzzz1) `C("comment",8'h /* c */ `D3,8'd165)
`C("line",16'h
  be_ef,16'd48879) `C("base",16`HEX be_ef,16'd48879) `C("octal",9'o
  777,9'd511) end endmodule

//= base_without_digits reject VA0004
module t; reg [7:0] a; initial begin a = 8'h; a = 1; $display("ok=1"); end endmodule

//= base_without_digits_line reject VA0004
module t; reg [7:0] a; initial begin a = 8'b
 ; $display("ok=1"); end endmodule

//= directives_share_a_line ok
// 19.4, 19.3.2: `undef takes a name, not the rest of its line; the `endif after it counts, also in a skipped group
`define A 1
`ifdef A `undef A `endif
`ifdef NONE `undef B `endif
`ifdef NONE `timescale 1ns/1ns `endif
`ifdef NONE `default_nettype none `else `define C2 7 
`endif
module t;
`ifdef A
initial `C("undef",1,0)
`else
initial `C("undef",1,1)
`endif
initial `C("else",`C2,7) endmodule

//= macro_formal_missing reject VA0102
// A.9.3, 19.3.1: list_of_formal_arguments ::= formal_argument_identifier { , formal_argument_identifier }
`define F(a,) a
module t; initial $display("ok=1 %d",`F(1)); endmodule

//= macro_formal_twice reject VA0102
`define F(a,a) a
module t; initial $display("ok=1 %d",`F(1,2)); endmodule

//= backslash_at_line_end reject VA0001
// 3.7.1: a backslash starts an escaped identifier; only the text of a macro goes on after one that ends the line (19.3.1)
module t; initial \
$display("ok=1"); endmodule

//= macro_over_lines ok
`define SUM(a, b) (a \
  /* a comment */ \
  + b) // not part of the text
module t; initial `C("sum",`SUM(1,2),3) endmodule

//= line_in_macro ok
// LRM 10.7 and IEEE 1800-2017 22.13: `__LINE__ is the current input line: that of the macro's use, not of its definition
module t; integer a, b, c;
`define HERE(v) v = `__LINE__
`define THERE(v) `HERE(v)
`line 100 "x.v" 0
initial begin `HERE(a);
 `THERE(b); c = `__LINE__;
 `C("one",a,100) `C("two",b,101) `C("plain",c,101) end endmodule

//= directives_in_a_macro ok
// 19.3.1: the macro text is any text; its directives take effect where the macro is used
`define RESET `resetall `timescale 1ns/1ps
`define PICK(n) `ifdef BIG n + 100 `else n `endif
`define SET(n, v) `define n v
`define DROP(n) `undef n
`RESET
`SET(FOUR, 4)
module t; initial begin
`C("small",`PICK(1),1)
`define BIG
`C("big",`PICK(1),101)
`C("four",`FOUR,4)
`DROP(FOUR)
`ifdef FOUR
`C("dropped",0,1)
`endif
#1.25 `C("scale",$realtime == 1.25,1'b1) end endmodule

//= conditional_open_in_macro reject VA0103
`define OPEN `ifdef NONE
`OPEN
module t; initial $display("ok=1"); endmodule

//= resetall_in_module_by_macro reject VA1100
`define RESET `resetall
module t;
`RESET
initial $display("ok=1"); endmodule
