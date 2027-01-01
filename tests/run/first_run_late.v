//@ args: --run
// A block that waits for a net which has been x from the beginning runs for the first time when a kernel has just been entered: two clocks,
// one of them in the kernel's own cycle, and a variable that could be forced between them. (The program did not run it.)
module first_run_late;
  reg clk = 0, ck2 = 0;
  reg [7:0] cfg = 3;
  reg [3:0] r1, m;
  reg [0:0] c5;
  reg [7:0] r10;
  reg r16;
  wire y9 = c5;
  wire g18 = cfg[7];
  wire [7:0] q = r1 ^ r10;
  always #7 ck2 = ~ck2;
  always @(posedge clk) r1 <= #2 cfg;
  always @* begin c5 = r1; if (r1[0]) c5 = c5 + cfg[6:3]; end
  always @(posedge ck2) m <= #2 r1;
  always @* r10 = {8{y9}};
  always @(posedge g18) r16 <= 1;
  initial begin
    $dumpfile("first_run_late.vcd");
    $dumpvars;
    if (cfg == 99) force c5 = 0;
    #5 clk = 1;
    #5 clk = 0;
    #4 $display("%0t %h %h", $time, q, r10);
    $finish(0);
  end
endmodule
