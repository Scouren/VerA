//@ args: --emit=rtlil
// yosys: it writes the parts of a target one after the other: a later index sees what an earlier part wrote
// A target of several parts: every index is evaluated before any part is written, and where two
// parts name one bit the left one stays, as in `vamsc --run`. An index that is unknown or outside
// the range writes nothing (IEEE 1364-2005 5.2.2).
module targets_order(input clk, input [1:0] s, input [2:0] v, input [3:0] d, output reg [3:0] a, b, output reg [2:0] c,
                     output [3:0] m0, m1);
  reg [1:0] i;
  always @* begin
    a = 0;
    b = 0;
    i = s;
    {a[i], i} = v;  // a[s], not a[v[1:0]]
    i = s;
    {i, b[i]} = v;
  end
  always @(posedge clk) {c[2:1], c[1:0]} <= d;  // c[1] is d[2]

  reg [3:0] m[0:2];
  always @(posedge clk) begin
    m[s] <= d;
    m[2'bx1] <= 4'd5;
    m[3] <= 4'd6;
  end
  assign m0 = m[0], m1 = m[v];
endmodule
