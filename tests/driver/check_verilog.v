//@ revisions: legal unknown dumped
//@[unknown] args: -D UNKNOWN
//@[unknown] exit: 1
//@[dumped] args: --dump=hir
//@[dumped] exit: 2
// A check of a Verilog file knows all of the language: it is elaborated, as `--run` does it.
module check_verilog;
  reg [3:0] count;
  wire carry;
  assign carry = &count;
  initial begin
    count = 0;
    repeat (3) #1 count = count + 1;
  end
  ripple u(count, carry);
`ifdef UNKNOWN
  initial absent = 1;
`endif
endmodule
module ripple(input [3:0] a, input b);
  always @(posedge b) $display("never printed by a check");
endmodule
