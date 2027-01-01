//@ args: --emit=rtlil
// cosim: clean
// Loops whose number of iterations is a signal: they end at the largest one its width allows
// (IEEE 1364-2005 9.6: a negative count is no iteration).
module loops_counted(input [2:0] n, input signed [2:0] k, input [7:0] a, output reg [7:0] r, l, output reg [3:0] first);
  integer i;
  always @* begin
    r = a;
    repeat (n) r = {r[0], r[7:1]};
  end
  always @* begin
    l = a;
    repeat (k) l = l << 1;
  end
  always @* begin
    first = 0;
    for (i = 0; i < 8 && !a[i]; i = i + 1) first = first + 1;
  end
endmodule
