//@ args: --run
// A value that logic keeps at an unknown selector and that only the test bench reads: evaluated in every cycle all the same.
module top;
  reg clk = 0; reg [3:0] n = 0; reg [1:0] s = 0, t = 0; reg [31:0] acc = 1; reg [79:0] big = 1;
  reg [7:0] v; reg [71:0] w;
  always @* case (s) 0: v = 8'h11; 1: v = 8'h22; 2: v = 8'h33; 3: v = 8'h44; endcase
  always @* case (t) 0: w = 72'h11; 1: w = 72'h22; 2: w = 72'h33; 3: w = 72'h44; endcase
  always @(posedge clk) begin n <= n + 1; acc <= acc * 5 + n; big <= {big[70:0], big[79:71]} ^ acc;
    s <= n == 9 ? 2'b0x : acc[3:2]; t <= n == 9 ? 2'bx1 : acc[4:3]; end
  integer i;
  initial begin
    for (i = 0; i < 40; i = i + 1) begin #5 clk = 1; #5 clk = 0;
      if (i % 16 == 9 || i == 30) $display("%0d %b %h %h %h %h", i, s, v, w, acc, big); end
    $finish;
  end
endmodule
