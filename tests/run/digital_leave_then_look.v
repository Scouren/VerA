//@ args: --run
// A thread writes a register that one kernel holds, in the step of a clock edge for another, and goes on without an event:
// what it reads after the delay has settled. (Found by the fuzzer: designs 5087.)
module cell_t(input clk, input rst, input [15:0] seed, output [31:0] q);
  reg [7:0] r1; reg [15:0] r2; wire w0 = rst ? 1 : r2;
  always @(posedge clk) if (rst) r2 <= seed; else r2 <= {r2[14:0], r2[15]};
  always @(negedge clk) if (rst) r1 <= 0; else r1 <= 8'ha7;
  assign q = r1 ^ r2 ^ w0;
endmodule
module top;
  parameter N = 40;
  reg clk, rst;
  wire [31:0] q [0:N-1];
  genvar g;
  generate for (g = 0; g < N; g = g + 1) begin : u cell_t c(.clk(clk), .rst(rst), .seed(16'h1357 + g * 291), .q(q[g])); end endgenerate
  integer k; reg [31:0] sum;
  task show; begin sum = 0; for (k = 0; k < N; k = k + 1) sum = {sum[30:0], sum[31]} ^ q[k]; $display("%0t %h %h %h", $time, sum, q[0], q[N-1]); end endtask
  initial begin
    clk = 0; rst = 1; sum = 0;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    repeat (71) begin #5 clk = 1; #5 clk = 0; end
    show; rst = 1; #1 show; rst = 0;
    repeat (18) begin #5 clk = 1; #5 clk = 0; end
    show; u[6].c.r2 = 1; show; rst = 1; #1 show; rst = 0;
    repeat (18) begin #5 clk = 1; #5 clk = 0; end
    show; u[6].c.r2 = 1; rst = 1; #1 show; rst = 0;
    $finish;
  end
endmodule
