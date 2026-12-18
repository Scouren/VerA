//@ check: vpi
//@ run: relations.c
// Relations of the behavioural and structural objects (IEEE 1364-2005 26.6): io
// declarations, a primitive's and an assignment's delays as written (26.3.4),
// case items' expressions, a replication's operands, the source text of an
// expression, an event statement's event, a function call's function and arguments.
`timescale 1ns/1ns
module rel;
  reg [3:0] a, b;
  reg [7:0] r;
  integer n;
  wire y, w;
  event go;
  and #(2, 3) g1(y, a[0], a[1]);
  assign #5 w = a[2];
  function integer twice;
    input [3:0] v;
    twice = v * 2;
  endfunction
  initial begin
    a = 4'd9;
    case (a)
      4'd1, 4'd2: b = 0;
      default: b = 1;
    endcase
    r = {2{a[1:0]}};
    n = twice(a);
    -> go;
  end
endmodule
