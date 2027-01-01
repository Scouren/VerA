//@ args: --run
// Tasks with delays and events in them (10.2), enabled from several threads: they have one set of
// variables, so that a second enable finds what the first one is doing (10.2.3). And a memory of the bench.
module mem(input clk, we, input [3:0] a, input [15:0] d, output reg [15:0] q);
  reg [15:0] m[0:15];
  integer i;
  initial for (i = 0; i < 16; i = i + 1) m[i] = i;
  always @(posedge clk) begin if (we) m[a] <= d; q <= m[a] ^ {12'd0, a}; end
endmodule
module top;
  reg clk = 0, we = 0;
  reg [3:0] a = 0;
  reg [15:0] d = 0, v, sum = 0, w;
  reg [15:0] model[0:15];
  wire [15:0] q;
  integer i, hits = 0, late = 0;
  mem u(clk, we, a, d, q);
  always #5 clk = ~clk;
  task tick(input integer n); repeat (n) @(posedge clk); endtask
  task write(input [3:0] at, input [15:0] x); begin
    @(negedge clk) we = 1; a = at; d = x; model[at] = x; tick(1); #1 we = 0; end endtask
  task read(input [3:0] at, output [15:0] x); begin : body
    @(negedge clk) a = at; tick(1); #2 x = q;
    if (at == 3) disable body;                 // out of the block, back to the caller
    x = x ^ {12'd0, at}; end endtask
  task shared(input integer n); integer j; begin for (j = 0; j < n; j = j + 1) #3 hits = hits + j; end endtask
  initial begin
    for (i = 0; i < 16; i = i + 1) model[i] = i;
    for (i = 0; i < 40; i = i + 1) begin
      write(i * 7, i * 16'h1357);
      read(i * 5, v);
      if (v !== model[(i * 5) % 16]) late = late + 1;
      sum = {sum[14:0], sum[15]} ^ v;
      if (i % 10 == 9) $display("%0t %h %0d %0d", $time, sum, late, hits);
    end
    model[16'hx] = 1; w = model[i];             // no such element; element 40 is none either
    $display("%h %h %h", w, model[5], model[15]);
    $finish;
  end
  initial begin #2; repeat (6) begin shared(5); #100; end end
  initial begin #6; repeat (9) begin shared(3); #60; end end
endmodule
