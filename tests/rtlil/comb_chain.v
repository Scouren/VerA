//@ args: --emit=rtlil
// A combinational chain, each stage written before the one that feeds it: cells and
// `connect`s have no order, so nothing has to be sorted. The adder shows the widths:
// `sum` needs one bit of a + b + c, so both additions are one bit wide; `carry`
// compares the whole sum, which takes three bits.
// cosim: a=1 : b=1 : c=1 : a=0 : b=0 c=0
module comb_chain(a, b, c, y, sum, carry);
  input a, b, c;
  output y, sum, carry;
  wire n1, n2, n3, y, sum, carry;
  assign y = n3 | c;
  assign n3 = ~n2;
  assign n2 = n1 ^ b;
  assign n1 = a & b;
  assign sum = a + b + c;
  assign carry = (a + b + c) > 1;
endmodule
