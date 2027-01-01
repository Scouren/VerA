//@ check: vpi
//@ run: files.c
//@ args: -I {here}/inputs/none -I {here}/inputs/files -y {here}/inputs/files -DDEPTH=3 +given=7
// A design in several files: `include through the second directory, a library module of -y, a macro of
// the command line, `line, a plusarg. An application reads names and places as they were written.
`include "part.vh"
module files;
  wire [`WIDTH-1:0] y;
  reg [`WIDTH-1:0] a;
  integer given;
  inverter #(.W(`WIDTH)) u(y, a);
`line 100 "elsewhere.v" 0
  reg here;
  initial begin
    a = `DEPTH;
    if (!$value$plusargs("given=%d", given)) given = 0;
    #1 $display("%b %0d", y, given);
    $places;
  end
endmodule
