//@ args: -x verilog-ams --dump=hir
// -x overrides the language implied by the extension, as with gcc: this .v file is
// compiled as Verilog-AMS and may contain analog code.
`include "disciplines.vams"
module m(a);
  inout a;
  electrical a;
  analog I(a) <+ V(a);
endmodule
