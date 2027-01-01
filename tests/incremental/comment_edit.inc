# A change inside a comment (same length) re-lexes the file and stops: the tokens are
# identical, so neither the preprocessor nor anything after it runs.
#@ args: -x verilog-a --stop-after=sema
=== file main.va
// revision 1
module m;
  parameter real r = 1;
endmodule
=== build
errors: 0
ran: tokens preprocessed ast module_hir
=== file main.va
// revision 2
module m;
  parameter real r = 1;
endmodule
=== build
errors: 0
ran: tokens=1
not-ran: preprocessed ast item_tree globals module_hir
