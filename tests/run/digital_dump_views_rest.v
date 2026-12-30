//@ args: --run
// Nets that only a dump looks at are evaluated when a register or an input under them has changed: blocks that work once
// in a while, one whose register goes and comes back before the dump looks again, x that comes and goes, a latch, a
// memory, a net that a $display asks for in between, components that leave their kernels (force) and return.
module block #(parameter EVERY = 1, ME = 0) (input clk, input rst, input [7:0] t, input [7:0] d, output reg [7:0] r);
  wire go = t % EVERY == ME % EVERY;
  wire [7:0] sum = r + d, twice = {r[6:0], 1'b0}, mix = twice ^ {8{r[3]}}; wire odd = ^mix;
  reg [7:0] held, m [0:3]; wire [7:0] seen = m[r[1:0]] ^ held; reg z;
  always @* if (go) held = mix;
  always @(posedge clk) if (rst) begin r <= ME; m[ME % 4] <= ME; z <= 0; end
    else if (go) begin r <= sum ^ {7'd0, odd}; m[r[1:0]] <= twice; z <= t == 40 ? 1'bx : r[0]; end
  wire zz = z & r[1], still = ME % 2;
endmodule
module top;
  reg clk = 0, rst = 1; reg [7:0] t = 0, d = 1; wire [7:0] r [0:3]; reg flip = 0; reg [8*100:1] text; integer fd, k, sum;
  wire flop = ~flip, both = flop ^ r[0][0];
  block #(1, 0) a(clk, rst, t, d, r[0]);
  block #(5, 1) b(clk, rst, t, r[0], r[1]);
  block #(17, 2) c(clk, rst, t, r[1], r[2]);
  block #(200, 3) e(clk, rst, t, d, r[3]);
  always @(posedge clk) if (!rst) begin t <= t + 1; d <= {d[6:0], d[7] ^ d[5]}; end
  initial begin
    $dumpfile("digital_dump_views_rest.vcd"); $dumpvars;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end #1 rst = 0;
    for (k = 0; k < 120; k = k + 1) begin
      #5 clk = 1; #5 clk = 0;
      flip = 1; if (k % 9 == 0) $display("%b %b %h", flop, both, b.mix); flip = k % 7 == 3;
      if (k == 60) force c.r = 8'h5a;
      if (k == 63) release c.r;
    end
    #1 $dumpoff; $dumpflush;
    fd = $fopen("digital_dump_views_rest.vcd", "r"); k = 0; sum = 0;
    while ($fgets(text, fd)) begin
      k = k + 1;
      if (k > 60 && k < 160) $write("%0s", text);
      if (k > 3) for (sum = sum; text != 0; text = text >> 8) sum = sum * 31 + text[8:1];
    end
    $display("%0d lines, %h", k, sum);
  end
endmodule
