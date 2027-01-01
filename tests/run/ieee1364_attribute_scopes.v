//@ check: ui
//@ args: --run --std=1364-2005
//@ exit: 1
// IEEE 1364-2005 3.8: an attribute value is a constant expression, read in the innermost module
// or generate scope around it: a genvar and a parameter of that scope are constants there.
module leaf #(parameter W = 2) (input a);
  (* width = W, twice = 2 * W *) reg [W-1:0] r;
  reg v;
  (* bad = v *) reg s;                //~ ERROR VA0809
endmodule

module top;
  parameter P = 3;
  reg c;
  (* p = P *) leaf #(.W(4)) u1(c);
  (* p = c *) leaf u2(c);             //~ ERROR VA0809
  genvar i, j;
  generate
    for (i = 0; i < 2; i = i + 1) begin : outer
      localparam Q = i + 1;
      (* q = Q, i = i *) wire w;
      for (j = 0; j < 2; j = j + 1) begin : inner
        (* both = i * 2 + j, q = Q *) wire x;
        (* bad = w *) wire y;         //~ ERROR VA0809
      end
      (* after = Q + 1 *) wire z;
    end
  endgenerate
  (* i = i *) wire outside;           //~ ERROR VA0809
endmodule
