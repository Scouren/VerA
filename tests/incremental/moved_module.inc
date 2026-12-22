# A declaration added to the first module moves the tokens and syntax nodes of the others.
# They are not analysed again, and the warning in the last one points to its new line.
#@ args: -x verilog-a --stop-after=opt
=== file main.va
`include "disciplines.vams"
module first(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 1.0 * V(a, b);
endmodule
module second(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 2.0 * V(a, b);
endmodule
module third(a, b);
  inout a, b;
  electrical a, b;
  real idle;
  analog I(a, b) <+ 3.0 * V(a, b);
endmodule
=== build
errors: 0
diag: main.va:15:8
ran: module_hir=3 module_amir=3
=== file main.va
`include "disciplines.vams"
module first(a, b);
  inout a, b;
  electrical a, b;
  real unused;

  analog I(a, b) <+ 1.0 * V(a, b);
endmodule
module second(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 2.0 * V(a, b);
endmodule
module third(a, b);
  inout a, b;
  electrical a, b;
  real idle;
  analog I(a, b) <+ 3.0 * V(a, b);
endmodule
=== build
errors: 0
diag: main.va:5:8
diag: main.va:17:8
ran: module_text=3 module_hir=1 module_amir=1
not-ran: elaborate
