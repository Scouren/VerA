// 2,000 flip-flops in a chain (tests/host/vdev_host.zig): 4,000 processes,
// so a tick boundary is about 1 MB. `initState` returns a `State` by value,
// which ESPice's host overflowed the stack on while `State` held the
// boundaries (L15b, ESPice dev/digital-bridge "V4").
`timescale 1ns/1ps
module v_dff(input clk, input d, output reg q);
  initial q = 1'b0;
  always @(posedge clk) q <= d;
endmodule
module v_dff_procs(input clk, input d, output q);
  wire [2000:0] s;
  assign s[0] = d;
  genvar i;
  generate
    for (i = 0; i < 2000; i = i + 1) begin : st
      v_dff f(.clk(clk), .d(s[i]), .q(s[i + 1]));
    end
  endgenerate
  assign q = s[2000];
endmodule
