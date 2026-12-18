//@ args: --run
// Values and expressions of IEEE 1364-2005 clauses 3 to 5: based literals, x and z,
// the sizing rules of Table 5-22, signed and unsigned arithmetic (5.5), selects,
// concatenation and replication.
module top;
  reg [7:0] a, b;
  reg signed [7:0] s;
  reg [3:0] n;
  reg [15:0] w;
  integer i;
  real r;
  initial begin
    a = 8'hF0; b = 8'b0000_1111;
    $display("and=%b or=%b xor=%b not=%b", a & b, a | b, a ^ b, ~a);
    // 5.4.1: the operands of + are extended to the width of the context before adding.
    w = a + 8'h20;
    $display("sum16=%h carry9=%b", w, {1'b0, a} + 9'h020);
    // Self-determined: the result of an 8-bit add is 8 bits wide.
    $display("sum8=%h", {a + 8'h20});
    s = -8'sd3;
    $display("signed %0d unsigned %0d shift %0d %0d", s, $unsigned(s), s >>> 1, s >> 1);
    // One unsigned operand makes the whole expression unsigned (5.5.1).
    $display("lt signed %b mixed %b", s < 8'sd2, s < 8'd2);
    n = 4'b1x0z;
    $display("n=%b %h %d red=%b eq=%b ceq=%b", n, n, n, &n, n == 4'b1x0z, n === 4'b1x0z);
    $display("x arith %b", n + 4'd1);
    $display("select %b %b %b", a[7:4], a[0], a[5 -: 2]);
    $display("concat %h repl %b", {a, b}, {2{2'b10}});
    i = 7 / 2;  r = 7 / 2.0;
    $display("int %0d real %0.2f rem %0d %0d pow %0d", i, r, -7 % 3, 7 % -3, 2 ** 10);
    $display("cond %h", n[0] ? 8'h0F : 8'hF0);
    $display("unsized %0d %0d sized %0d", 'h7fffffff + 1, 4'd15 + 1, 4'd15 + 4'd1);
  end
endmodule
