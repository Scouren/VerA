# Changing a parameter default changes the module's interface: elaboration runs again
# (the instance now gets a different value), and so does the edited module. The parent,
# whose own text did not change, is not recompiled.
#@ args: -x verilog-a --dump=elab --stop-after=opt
=== file main.va
`include "disciplines.vams"
module res(a, b);
  inout a, b;
  electrical a, b;
  parameter real r = 1k from (0:inf);
  analog I(a, b) <+ V(a, b) / r;
endmodule
module top(a, b);
  inout a, b;
  electrical a, b;
  res r1 (a, b);
endmodule
=== build
errors: 0
output: r1: res (r=1000)
=== file main.va
`include "disciplines.vams"
module res(a, b);
  inout a, b;
  electrical a, b;
  parameter real r = 5k from (0:inf);
  analog I(a, b) <+ V(a, b) / r;
endmodule
module top(a, b);
  inout a, b;
  electrical a, b;
  res r1 (a, b);
endmodule
=== build
errors: 0
ran: elaborate const_value module_amir=1
output: r1: res (r=5000)
