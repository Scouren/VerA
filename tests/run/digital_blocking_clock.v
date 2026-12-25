//@ args: --run --std=1364-2005
// `=` in clocked blocks: a counter that a process of the other edge reads, and a clock made of it. What the
// clock wakes runs before the updates that `<=` makes at that edge (11.3): `old` has the last value of `r`.
module tb;
  reg clk = 0, rst = 0, slow, ck2 = 0;
  reg [7:0] count, r, old, leds, sum, tap;
  always #5 clk = ~clk;
  initial #7 forever #5 ck2 = ~ck2;            // never at the same time as clk
  always @(posedge clk) if (rst) begin count = 0; slow = 0; end else begin count = count + 1; if (count[1:0] == 0) slow = ~slow; end
  always @(posedge clk) if (rst) r <= 0; else r <= r + 3;
  always @(posedge slow or posedge rst) if (rst) leds <= 1; else leds <= {leds[6:0], leds[7] ^ leds[5]};
  always @(posedge slow or posedge rst) if (rst) old <= 0; else old <= r;
  always @(negedge clk) if (rst) sum <= 0; else sum <= {sum[6:0], sum[7]} ^ count ^ leds;
  always @(posedge ck2) tap <= count + old;
  initial begin
    #1 rst = 1; #21 rst = 0;
    repeat (12) @(negedge clk) $display("%b %h %h %h %h", slow, r, old, leds, sum);
    #5000 $display("%h %h %h %h %h", r, old, leds, sum, tap);
    $finish;
  end
endmodule
module meet;                                   // two clocks that meet now and then
  reg a = 0, b = 0, rst = 1;
  reg [7:0] n, m, s;
  wire [7:0] twice = n << 1;
  always #5 a = ~a;
  always #7 b = ~b;
  always @(posedge a) if (rst) n = 0; else n = n + 1;
  always @(posedge b) if (rst) begin m <= 0; s <= 0; end else begin m <= twice; s <= {s[6:0], s[7]} ^ m ^ n; end
  initial begin #20 rst = 0; #4000 $display("%h %h %h", n, m, s); end
endmodule
