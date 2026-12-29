//@ args: --emit=rtlil
// The names of RTLIL are flat: element 1 of an array kept as registers is `m[1]`, `w` in a block `g` is
// `g.w`. An escaped identifier of the source may be spelled the same (IEEE 1364-2005 3.7.1).
module leaf(input a, output y);
  assign y = ~a;
endmodule

module names(input clk, input [3:0] d, input a, output reg [3:0] q, output [3:0] \m[1] , output [2:0] y);
  reg [3:0] m[0:1];
  always @(posedge clk) begin
    m[0] <= d;
    m[1] <= m[0];
    q <= m[1];
  end
  assign \m[1] = d + 1;

  wire \g.w ;
  if (1) begin : g
    wire w;
    leaf u(a, w);
    assign y[0] = w;
  end
  leaf \g.u (d[0], \g.w );
  assign y[2:1] = {\g.w , a};
endmodule
