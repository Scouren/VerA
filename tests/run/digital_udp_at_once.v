//@ args: --run --std=1364-2005
// A flip-flop from a library without a delay has its new value at once: `#0` sees it, and what it clocks takes the old
// value of a register that the same clock is about to write with `<=`. At its own clock everybody takes its old value.
primitive uff(q, d, c); output q; reg q; input d, c;
  table 0 r : ? : 0; 1 r : ? : 1; ? n : ? : -; * ? : ? : -; endtable
endprimitive
module ff(input D, input CK, output Q); uff (Q, D, CK); endmodule

module sees_at_once;
  reg clk = 0, d = 0; wire q, y; real none = 0;
  ff u(d, clk, q);
  assign y = q ^ d;
  initial begin
    #5 clk = 1; #0 $display("#0   %b %b", q, y);
    #5 clk = 0; d = 1; #5 clk = 1; #(none) $display("#0.0 %b %b", q, y);
  end
endmodule

module clocks_others;
  reg clk = 0, t = 0, r = 0, s = 0; wire half, q; integer k;
  ff divide(t, clk, half);
  ff takes(r, half, q);
  always @(posedge clk) begin r <= ~r; t <= ~t; end
  always @(posedge half) s <= r;
  initial begin
    #20;
    for (k = 0; k < 6; k = k + 1) begin #5 clk = 1; #5 clk = 0; $display("divided %b: %b %b %b", half, r, s, q); end
  end
endmodule

module same_clock;
  reg clk = 0, d = 0; reg before, after; wire a, b, c; integer k;
  always @(posedge clk) before <= a;
  ff third(b, clk, c); ff second(a, clk, b); ff first(d, clk, a);
  always @(posedge clk) after <= a;
  initial begin
    #100;
    for (k = 0; k < 8; k = k + 1) begin
      #5 clk = 1; #0 $display("shift %b %b%b%b", d, a, b, c); #1 $display("      %b %b", before, after);
      d = k[1]; #4 clk = 0;
    end
  end
endmodule
