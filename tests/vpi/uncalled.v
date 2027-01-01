//@ check: vpi
//@ run: uncalled.c
//@ args: +n=40
// An application that nothing can call any more once it is loaded: the run is one without it, but for the channels of files, which are
// those of a run beside an application (IEEE 1364-2005 27.22: 2 is the standard error, 4 the log file).
module uncalled;
  reg clk = 0, rst = 1;
  reg [31:0] state[0:3], sum;
  integer i, n, fd;
  wire [31:0] mixed = state[0] ^ (state[1] << 3) ^ (state[3] >> 5);
  always #5 clk = ~clk;
  always @(posedge clk)
    if (rst) for (i = 0; i < 4; i = i + 1) state[i] <= i * 32'h9e3779b9 + 1;
    else begin
      state[0] <= mixed + state[2];
      for (i = 1; i < 4; i = i + 1) state[i] <= state[i - 1];
    end
  always @(posedge clk) sum <= rst ? 0 : sum + mixed;
  initial begin
    fd = $fopen("uncalled.txt");
    $display("channel %0d", fd);
    $fdisplay(fd | 1, "to both");
    $fdisplay(2, "to the standard error");
    $fclose(fd);
    if (!$value$plusargs("n=%d", n)) n = 0;
    #12 rst = 0;
    repeat (n) @(posedge clk);
    #1 $display("%0t %h", $time, sum);
    $finish(0);
  end
endmodule
