//@ check: ui
//@ args: -x verilog --run --stop-after=elab
// Verilog-AMS 6.5.7.1: a net port and the whole net joined to it have one size.
// (Under --std=1364-2005 the connection is an assignment, 12.3.9.2.)
module copy(output [1:0] out, input [1:0] in);
  assign out = in;
endmodule
module top;
  wire i1;
  wire [1:0] o1;
  reg [2:0] r;
  copy c1(o1, i1); //~ ERROR VA0808
  copy c2(o1, r);
endmodule
