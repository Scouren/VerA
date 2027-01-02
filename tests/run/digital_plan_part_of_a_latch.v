//@ args: --run --verify-each
// Latches that write some bits of a variable, or one element of an array, beside logic that reads others, which nobody writes (they are x): no
// loop, and neither has to come before the other.
module digital_plan_part_of_a_latch;
  reg c = 0; reg [3:0] a = 0, s = 4'h9;
  reg [63:0] l, k; reg [3:0] m [0:3];
  always @* if (c) l[62:59] = a;
  always @* if (c) k[7] = a[0];
  always @* if (c) m[2] = ~a;
  wire [3:0] r = s & {4{|l[34]}}, t = s & m[1], u = s & {4{k[8]}}, v = l[62:59] ^ m[2] ^ {4{k[7]}};
  initial begin
    #1 a = 5; #1 $display("%b %b %b %b", r, t, u, v);
    #1 c = 1; #1 $display("%b %b %b %b", r, t, u, v);
    #1 a = 6; s = 2; #1 $display("%b %b %b %b", r, t, u, v);
    #1 c = 0; a = 1; #1 $display("%b %b %b %b", r, t, u, v);
    $finish;
  end
endmodule
