//@ args: --run
// A clock that a register makes, over a wire, and a thread of the bench that loads a register on that clock with `<=` at edges of the first one: the component
// leaves its kernels between its cycle and the logic behind it, where the edge of the wire is still to be found. An edge that is not heard then, a rise,
// makes the next fall no change for who waits for it. `beats` counts them, and nobody but ck moves it. (The other edge: digital_leave_keeps_a_fall.v.
// The loads come at every phase of ck, and far enough apart for the component to be in again. Somebody has to read `load`.)
`timescale 1ns/1ns
module digital_leave_keeps_a_rise;
  reg clk, div; reg [9:0] beats, load; integer i;
  always @(posedge clk) div <= ~div;
  wire ck = div;
  always @(negedge ck) beats <= beats + 1;
  always @(negedge ck) load <= load + 1;
  initial forever begin @(posedge clk); if (i % 33 == 4) load <= 100; end
  initial begin
    clk = 0; div = 1; beats = 0; load = 0;
    for (i = 1; i <= 640; i = i + 1) begin #5 clk = 1; #5 clk = 0; end
    $display("beats %0d, load %0d: %s", beats, load, beats === 320 ? "good" : "bad");
    $finish;
  end
endmodule
