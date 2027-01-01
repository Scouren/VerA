//@ check: ui
//@ args: -x verilog --run --stop-after=elab
// IEEE 1364-2005 12.8.2: a defparam resolved before a generate block exists, whose
// name resolves elsewhere once the block is elaborated.
module m;
  m1 n();
endmodule
module m1;
  parameter p = 2;
  defparam m.n.p = 1; //~ ERROR VA0812
  generate
    if (p == 1) begin : m
      m2 n();
    end
  endgenerate
endmodule
module m2;
  parameter p = 3;
endmodule
