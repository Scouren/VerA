//@ args: --emit=rtlil
// Expressions follow the compiled model: 32-bit two's-complement integers, of which a
// write keeps bit 0. Each value is emitted with the bits it can need:
//   lt     a - b is in [-1, 1]: a 2-bit signed subtraction and a signed comparison
//   neg    -a is 0 or -1: 2 bits, signed
//   quot   division by a signal: unsigned $div, and a $mux that gives 0 for a zero
//          divisor (the compiled model's answer; Yosys leaves it undefined)
//   rem    a constant divisor that is not zero needs no such $mux
//   sdiv   a signed division: 3 bits hold every quotient of a by (b - c)
//   prod   multiplication, then an equality with a constant
//   inv    ~c is -1 or -2, never 0: the model's `if (~c)` is always taken
// cosim: a=1 : b=1 : c=1 : a=0 : b=0 : c=0 : a=1 b=1
module arith(a, b, c, lt, neg, quot, rem, sdiv, prod, inv);
  input a, b, c;
  output lt, neg, quot, rem, sdiv, prod, inv;
  wire lt, neg, quot, rem, sdiv, prod;
  reg inv;
  assign lt = a - b < 0;
  assign neg = -a < 0;
  assign quot = (a + b) / c;
  assign rem = (a + b + c) % 2;
  assign sdiv = (a / (b - c)) < 0;
  assign prod = (a * b + c) == 2;
  always @* begin
    inv = 0;
    if (~c) inv = a;
  end
endmodule
