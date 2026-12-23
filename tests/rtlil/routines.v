//@ args: --emit=rtlil
// cosim: clean
// Functions and tasks are inlined; a recursive one ends where its arguments are constants.
module routines(input clk, input [7:0] a, b, output [7:0] big, output [3:0] cnt, output [15:0] fac, output reg [7:0] lo, hi, output reg [7:0] acc = 0);
  parameter N = 5;
  function [7:0] max(input [7:0] x, y);
    max = x > y ? x : y;
  endfunction
  function automatic integer factorial(input integer n);
    factorial = n <= 1 ? 1 : n * factorial(n - 1);
  endfunction
  function [3:0] count(input [7:0] v);
    integer k;
    begin
      count = 0;
      for (k = 0; k < 8; k = k + 1) count = count + v[k];
    end
  endfunction
  task sort(input [7:0] x, y, output [7:0] l, h);
    if (x > y) begin l = y; h = x; end
    else begin l = x; h = y; end
  endtask
  task add(input [7:0] v);
    if (v[0]) acc <= acc + v;        // the task writes a register of the module
  endtask
  assign big = max(max(a, b), 8'd16);
  assign cnt = count(a);
  assign fac = factorial(N) + factorial(3);
  always @* sort(a, b, lo, hi);
  always @(posedge clk) add(b);
endmodule
