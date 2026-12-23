//@ check: ui
//@ args: --run --std=1364-2005
//@ exit: 1
// IEEE 1364-2005 4.10.3: a specify parameter is no part of the range of a declaration.
module top;
  specparam W = 3;
  reg [W:0] r;                  //~ ERROR VA0812
  reg [3:0] m [0:W];            //~ ERROR VA0812
  wire signed [3:W] s;          //~ ERROR VA0812
  initial r = W;                // an expression may use it
endmodule
