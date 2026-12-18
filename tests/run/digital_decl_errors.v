//@ args: --run
// Declaration rules of IEEE 1364-2005 clauses 4 and 12, checked while the hierarchy is
// built (before any behaviour is bound).
module leaf #(parameter W = 2) (input [W-1:0] a, output y);
  input extra;                      //~ ERROR VA0314
  assign y = ^a;
endmodule

module top;
  real x;
  reg [3:0] v;
  reg v;                            //~ ERROR VA0301
  wire [0:x] bad_range;             //~ ERROR VA0401
  parameter P = 1;
  localparam L = P + 1;
  defparam top.L = 3;               //~ ERROR VA0812
  leaf #(.NOPE(1)) u1(v[1:0], );    //~ ERROR VA0503
  nosuchmodule u2();                //~ ERROR VA0501
endmodule
