//@ args: --emit=rtlil
// cosim: clean
// Clocked processes: both edges, enables, synchronous and asynchronous resets of both
// polarities, a register that the reset leaves alone, `=` and `<=` in one process.
module registers(input clk, rst, rst_n, en, input [7:0] d, output reg [7:0] plain, fall, enabled, sync, high, low, both, output reg [3:0] free, output reg [7:0] seq, output reg q1, q2);
  initial begin plain = 0; fall = 1; enabled = 2; sync = 3; high = 4; low = 5; both = 6; free = 7; seq = 8; q1 = 0; q2 = 1; tmp = 0; end
  reg [7:0] tmp;
  always @(posedge clk) plain <= d;                                  // $dff
  always @(negedge clk) fall <= d;
  always @(posedge clk) if (en) enabled <= d;                        // $dffe
  always @(posedge clk) if (rst) sync <= 0; else if (en) sync <= d;
  always @(posedge clk or posedge rst) if (rst) high <= 8'hf0; else high <= d;       // $adff
  always @(negedge clk or negedge rst_n) if (!rst_n) low <= 0; else if (en) low <= d;   // $adffe
  always @(posedge clk or posedge rst)
    if (rst) both <= 0;
    else begin
      both <= d;
      free <= d[3:0];                // not in the reset branch: it keeps its value during a reset
    end
  always @(posedge clk) begin
    tmp = d + 1;                     // seen by the statements after it
    if (en) tmp = tmp ^ seq;
    seq <= tmp;
    q1 <= q2;                        // a swap
    q2 <= q1;
  end
endmodule
