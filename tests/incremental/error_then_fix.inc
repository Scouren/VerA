# Introducing an error and fixing it again. The module that was never touched keeps its
# results throughout; after the fix only the edited module is compiled again.
#@ args: -x verilog-a --dump=amir
=== file main.va
`include "disciplines.vams"
module good(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 1.0 * V(a, b);
endmodule
module edited(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 2.0 * V(a, b);
endmodule
=== build
errors: 0
=== file main.va
`include "disciplines.vams"
module good(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 1.0 * V(a, b);
endmodule
module edited(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ gain * V(a, b);
endmodule
=== build
errors: 1
not-ran: module_amir
=== file main.va
`include "disciplines.vams"
module good(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 1.0 * V(a, b);
endmodule
module edited(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ 4.0 * V(a, b);
endmodule
=== build
errors: 0
ran: module_amir=1
output: const 4
