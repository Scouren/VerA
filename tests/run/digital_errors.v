//@ args: --run
// Rules of IEEE 1364-2005 the digital elaborator checks; each is refused with a
// diagnostic that names the clause.
module leaf(input a, output y);
  assign y = a;
endmodule

module top;
  reg r;
  wire w;
  reg [3:0] v;
  real x;
  parameter P = 4;
  integer i;
  assign r = 1'b0;                //~ ERROR VA0801
  initial w = 1'b0;               //~ ERROR VA0801
  initial P = 5;                  //~ ERROR VA0801
  initial v[0] = 1'b1;
  initial i = r[0];               //~ ERROR VA0802
  initial x = x % 2.0;            //~ ERROR VA0803
  initial i = {v, 5};             //~ ERROR VA0805
  initial i = undeclared_fn(1);   //~ ERROR VA0316
  initial $display("%d", $nosuchfunc(1));//~ ERROR VA0316
  leaf u1(.a(r), .nope(w));       //~ ERROR VA0808
  leaf u2(r, w, w);               //~ ERROR VA0504
  initial top.missing.q = 1;      //~ ERROR VA0810
endmodule
