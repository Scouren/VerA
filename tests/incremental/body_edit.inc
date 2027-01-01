# Editing the body of one module recompiles that module only.
# The syntax tree of the unit is new, but the tokens of `first` are not (module_text), so
# nothing about it is analysed again; elaboration is not repeated either because no module
# interface changed.
#@ args: -x verilog-a --dump=amir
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
=== build
errors: 0
ran: tokens preprocessed ast item_tree globals module_hir=2 elaborate module_amir=2
=== build
# nothing changed: nothing runs
not-ran: tokens preprocessed ast item_tree globals module_hir elaborate module_amir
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
  analog I(a, b) <+ 7.0 * V(a, b);
endmodule
=== build
errors: 0
ran: tokens=1 module_text=2 module_hir=1 module_amir=1
not-ran: elaborate
output: const 7
