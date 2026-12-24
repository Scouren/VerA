//@ args: --run
// 9.5: the expressions of a case statement are extended as signed only when all of them are; constant functions as well.
module top;
  function automatic [3:0] g; input [2:0] f; begin casez ({2{f}}) f: g = 1; 4'sbxxzx: g = 2; default: g = 3; endcase end endfunction
  function automatic [3:0] h; input signed [3:0] f; begin case (f) 6'sb111100: h = 1; 2'b11: h = 2; default: h = 3; endcase end endfunction
  function automatic [3:0] m; input signed [3:0] f; begin case (f) 6'sb111100: m = 1; 2'sb11: m = 2; default: m = 3; endcase end endfunction
  function automatic [3:0] n; input signed [3:0] f; begin case (f + 4'sd7) 6'sb001011: n = 1; 6'sb111011: n = 2; default: n = 3; endcase end endfunction
  localparam [3:0] a = g(3'bxxx), b = h(4'b1100), c = m(4'b1100), d = m(4'b1111), e = h(4'b1111), i = n(4'sd4);
  reg [2:0] x; reg [3:0] y, z, w;
  initial begin
    x = 3'bxxx; y = 4'b1100; z = 4'b1111; w = 4;
    $display("%0d %0d %0d %0d %0d %0d", a, b, c, d, e, i);
    $display("%0d %0d %0d %0d %0d %0d", g(x), h(y), m(y), m(z), h(z), n(w));
  end
endmodule
