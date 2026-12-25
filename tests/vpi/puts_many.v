//@ check: vpi
//@ run: puts_many.c
// Values that an application puts with a delay (IEEE 1364-2005 27.32), 30,000 of them, and what a
// vpiSchedEvent handle says when the place of its event has long been used by others.
`timescale 1ns / 1ns
module t;
  reg c, r;
  reg [7:0] v;
  integer edges, writes;
  initial begin c = 0; r = 0; edges = 0; writes = 0; #1 v = 0; end
  always @(posedge c) edges = edges + 1;
  always @(v) begin writes = writes + 1; if ($time > 100000) $display("%0t v=%0d", $time, v); end
  always @(r) if ($time > 100000) $display("%0t r=%b", $time, r);
endmodule
