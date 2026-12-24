//@ args: --run
// A clocked process that never does anything, and one whose own clock wakes it and prints, beside others.
module cell_t(input c1, c2, output reg [3:0] q, output reg [2:0] n);
  reg [2:0] r; reg half;
  always @(posedge c1) q <= q + 1;
  always @(posedge c2) repeat (2'b00) r <= 1;
  always @(posedge c1) half <= ~half;
  always @(posedge half) begin n <= n + 3; if (n == 6) $display("%0t half %h %h", $time, n, q); end
  always @(posedge c1) if (q == 5) $display("%0t whole %h %h", $time, n, q);
  initial begin q = 0; n = 0; half = 0; end
endmodule
module top;
  reg c1, c2; wire [3:0] q; wire [2:0] n;
  cell_t c(c1, c2, q, n);
  initial begin
    c1 = 0; c2 = 0;
    repeat (90) begin #5 c1 = 1; c2 = 1; #5 c1 = 0; c2 = 0; end
    #1 $display("%h %h %h", q, n, c.r);
    $finish;
  end
endmodule
