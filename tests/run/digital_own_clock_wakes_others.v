//@ args: --run
// The divided clock is a register of a kernel, but the process it wakes is in none (a delayed write of its memory
// keeps it out): it must be woken all the same (tools/digital_fuzz.py --kind clocks, seed 731027).
module top;
  reg c0, rst, div; reg [2:0] r20, r10; reg m0 [0:3];
  always @(posedge c0 or posedge rst) if (rst) div <= 0; else div <= ~div;
  always @(negedge c0) m0[r10] <= #3 1;
  always @(posedge div) if (rst) begin end else r20 <= 1'b1 !== m0[r10];
  initial begin #10 c0 = 0; forever #10 c0 = ~c0; end
  initial begin #5 rst = 1; #50 rst = 0; #11 $display("%b %b", div, r20); $finish; end
endmodule
