//@ args: --run
// A clock that the logic makes rises when the bench lets go of the reset, not at an edge of the clock. The block that it wakes prints, so the
// function of the bench's threads hands the cycle back to the event queue, with the time it is then (`$time`, IEEE 1364-2005 17.7.1): it had
// the time of an earlier cycle.
module cell_t(input clk, input rst, input en, input [15:0] seed, output [31:0] q);
  integer i; reg r0, r1; reg [0:12] r2; reg signed [7:0] r3; reg [1:0] c0; reg c1; reg [7:0] m1 [0:15];
  wire signed [7:0] w0 = m1[rst] + m1[r0]; wire w1, w2;
  and (w1, en, r0);
  xor (w2, r3[6], w1);
  always @* begin
    case (w1) 1'b1: ; default: c0[rst +: 1] = $unsigned((w0[en] << r1) - (en ^ r1)); endcase
    c1 = w2;
  end
  always @(negedge clk)
    if (rst) begin r3 <= seed; r1 <= seed; for (i = 0; i < 16; i = i + 1) m1[i] <= seed + i; end
    else if (!w1) r3 <= {8{~c1}};
  always @(posedge clk) if (rst) begin r0 <= 0; r2 <= seed; end
  assign q = r0 ^ r1 ^ r2 ^ r3 ^ w0 ^ w1 ^ w2 ^ c0 ^ c1;
endmodule
module top;
  reg clk, rst, en; wire [31:0] q;
  cell_t u(clk, rst, en, 16'h1357, q);
  always @(posedge q[0]) $display("rises at %0t: %b", $time, q);
  initial begin
    clk = 0; rst = 1; en = 0;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    repeat (20) begin #5 clk = 1; #5 clk = 0; end
    $display("%0t %b", $time, q);
    $finish;
  end
endmodule
