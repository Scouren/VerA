//@ args: --run
// A value change dump of an `always @*` block that has not run when the kernels take the design for the first time, for all it reads has been
// x from the start. When it has run, its variables lie elsewhere: each change of them is in the dump, in its own time step, though nobody
// else reads them.
module dut(input c0, input rst, input [2:0] sel, input [7:0] a);
  reg [7:0] r1 = 10;
  wire [63:0] s3;
  function [63:0] f4(input [7:0] x); f4 = x ^ ({r1, r1[4 -: 3]} ^ (r1 * 3'h3)); endfunction
  reg [32:0] y5;
  reg [1:0] y6;
  reg [32:0] r7 = 143;
  always @(*) begin
    y5 = s3 * s3[48:47];
    y6 = s3;
    if (sel) begin y6 = (sel % sel) - (~s3); if (sel) y5 = (sel ~^ sel) & (sel / 3'h5); end
  end
  assign s3 = f4(a);
  always @(negedge c0) if (rst) r7 <= 8'h5a;
endmodule
module top;
  reg c0, rst; reg [2:0] sel; reg [7:0] a; integer k, seed, fd, lines; reg [8*100:1] text;
  dut u0(c0, rst, sel, a);
  initial begin $dumpfile("digital_dump_first_run.vcd"); $dumpvars(0, u0); end
  initial begin #5 c0 = 0; repeat (20) #10 c0 = ~c0; end
  initial begin
    #7;
    for (k = 0; k < 24; k = k + 1) begin a <= $random(seed); #7; end
    $dumpflush; fd = $fopen("digital_dump_first_run.vcd", "r"); lines = 0;
    while ($fgets(text, fd)) begin lines = lines + 1; if (lines > 2) $write("%0s", text); end
    $finish;
  end
endmodule
