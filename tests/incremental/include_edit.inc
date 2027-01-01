# Only the edited header is re-lexed; the root file's tokens are reused. The macro value
# changed, so the module that uses it is recompiled.
#@ args: -x verilog-a --dump=amir
=== file main.va
`include "disciplines.vams"
`include "settings.vams"
module m(a, b);
  inout a, b;
  electrical a, b;
  analog I(a, b) <+ `GAIN * V(a, b);
endmodule
=== file settings.vams
`define GAIN 2.0
=== build
errors: 0
output: const 2
=== file settings.vams
`define GAIN 9.0
=== build
errors: 0
ran: tokens=1 preprocessed module_hir module_amir=1
output: const 9
