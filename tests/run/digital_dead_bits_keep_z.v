//@ args: --run
// Bits of a variable that nobody reads are left out; what is left of a value keeps its z : a mask with `&` (5.1.10) made it x.
module top;
  reg [7:0] n, part; wire a = f(n), b; reg t; wire [1:0] e = two(n[4:0]);
  function f(input [7:0] v); f = v[1]; endfunction
  function [7:0] two(input [4:0] v); two = {v, v[1]}; endfunction
  always @* part = n;
  always @* t = part[6];
  assign b = part[3];
  assign (weak0, weak1) b = part[5];
  initial begin
    n = 8'b0z0; #1 $display("%b %b %b %b", a, b, t, e);
    n = 8'bz1z1zxz0; #1 $display("%b %b %b %b", a, b, t, e);
    n = 8'b00100010; #1 $display("%b %b %b %b", a, b, t, e);
    n = 8'bzzzzzzzz; #1 $display("%b %b %b %b", a, b, t, e);
    $display("%b", f(n) === 1'bz);
  end
endmodule
