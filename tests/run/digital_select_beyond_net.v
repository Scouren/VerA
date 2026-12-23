//@ args: --run
// A bit beyond the ends of a net is x, but the kernel evaluates the logic that drives the net all the same: it must
// know the memory that logic reads (the compiler ended itself; tools/digital_fuzz.py --kind clocks, seed 710107).
module top;
  reg clk, rst; reg [15:0] m [0:3]; reg [3:0] n; reg q, div; integer i;
  wire [6:5] w = m[1] * 3;  wire [15:0] at = m[n[1:0]]; reg [15:0] o; always @(posedge clk) if (n[3]) m[n[1:0]] <= #3 at;
  always @(posedge clk) if (rst) div <= 0; else div <= ~div;
  always @(posedge clk) if (rst) n <= 0; else n <= n + 1;
  always @(posedge div) q <= n[0] ^ w[4];
  initial begin
    for (i = 0; i < 4; i = i + 1) m[i] = i;
    clk = 0; rst = 1; q = 0;
    repeat (2) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    repeat (20) begin #5 clk = 1; #5 clk = 0; end
    $display("%h %h", q, n);
    $finish;
  end
endmodule
