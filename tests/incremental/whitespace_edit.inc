# Inserting a blank line moves every token, so the front end re-runs; but the syntax
# tree and the HIR are position-independent and come out identical, so the optimiser
# and the code generator do not run again.
#@ args: -x verilog-a --dump=amir
=== file main.va
`include "disciplines.vams"
module m(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 3.0 * V(a, b);
endmodule
=== build
errors: 0
ran: module_amir=1
=== file main.va
`include "disciplines.vams"

module m(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 3.0 * V(a, b);
endmodule
=== build
errors: 0
ran: tokens=1 preprocessed
not-ran: module_amir elaborate
