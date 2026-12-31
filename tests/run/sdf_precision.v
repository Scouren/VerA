//@ args: --run --std=1364-2005 -w
// A delay of an SDF file is rounded to the precision of the module it is put on, as one in the source is
// (IEEE 1364-2005 19.8): 1.134 ns are 1.1 ns in `coarse` and 1.134 ns in `fine`.
`timescale 1ns / 100ps
module coarse
    (input a,
     output y);
  assign y = a;
  specify
    (a => y) = 0.5;
  endspecify
endmodule
`timescale 1ns / 1ps
module fine
    (input a,
     output y);
  assign y = a;
  specify
    (a => y) = 0.5;
  endspecify
endmodule
module t;
  reg a;
  wire y, z;
  coarse u(a,
           y);
  fine v(a,
         z);
  always @(y)
    $display("coarse %b at %.3f", y, $realtime);
  always @(z)
    $display("fine   %b at %.3f", z, $realtime);
  initial begin
    $sdf_annotate("sdf_precision.sdf");
    #10 a = 1;
    #10 a = 0;
    #10 $finish(0);
  end
endmodule
