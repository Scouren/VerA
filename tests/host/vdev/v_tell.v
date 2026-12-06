// A design that only prints (tests/host/vdev_host.zig): q is 0 from time 0
// and never moves, and "three" is printed at 3 ns, with nothing after it.
`timescale 1ns/1ps
module v_tell(q);
  output q;
  reg q;
  initial begin
    q = 0;
    #3 $display("three");
  end
endmodule
