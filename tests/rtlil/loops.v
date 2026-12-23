//@ args: --emit=rtlil
// cosim: clean
// for, while, repeat, a loop left by `disable`, one whose condition is a signal.
module loops(input [7:0] a, input [2:0] n, output reg [7:0] rev, output reg [3:0] ones, first, output reg [7:0] fill, output reg [15:0] sum);
  integer i;
  reg [7:0] t;
  always @* begin
    for (i = 0; i < 8; i = i + 1) rev[i] = a[7 - i];
    ones = 0;
    i = 0;
    while (i < 8) begin
      ones = ones + a[i];
      i = i + 1;
    end
    first = 8;
    begin : search
      for (i = 0; i < 8; i = i + 1)
        if (a[i]) begin
          first = i;
          disable search;
        end
    end
    fill = 0;
    for (i = 0; i < n; i = i + 1) fill[i] = 1;      // n is a signal: at most 7 times round
    t = a;
    sum = 0;
    repeat (3) begin : step
      if (t[0]) disable step;                        // `continue`
      sum = sum + t;
      t = t >> 1;
    end
  end
endmodule
