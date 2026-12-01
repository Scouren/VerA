// A design that stops (tests/host/vdev_host.zig): q is 0 from time 0 and
// `$stop` runs at 3 ns, whose line goes to stderr, not the transcript.
`timescale 1ns/1ps
module v_stop(q);
  output q;
  reg q;
  initial begin
    q = 0;
    #3 $stop;
  end
endmodule
