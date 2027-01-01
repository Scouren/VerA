//@ args: --run
// Hierarchy (IEEE 1364-2005 clause 12) and routines (clause 10): parameters overridden
// by order, by name and by defparam, localparam, generate loops and conditionals,
// arrays of instances, hierarchical names, tasks and functions (recursive when automatic).
module adder #(parameter W = 4, parameter INC = 1) (input [W-1:0] a, output [W-1:0] y);
  localparam MAX = (1 << W) - 1;
  assign y = a + INC;
  initial #1 $display("%m W=%0d INC=%0d MAX=%0d", W, INC, MAX);
endmodule

module bit_cell(input d, output q);
  assign q = ~d;
endmodule

module top;
  reg [7:0] a;
  wire [3:0] y0;
  wire [7:0] y1, y2;
  wire [3:0] inv;
  integer r;
  adder u0(a[3:0], y0);
  adder #(8, 2) u1(a, y1);
  adder #(.W(8)) u2(.y(y2), .a(a));
  defparam u2.INC = 5;
  bit_cell cells [3:0] (.d(a[3:0]), .q(inv));
  genvar g;
  generate
    for (g = 0; g < 3; g = g + 1) begin : stage
      wire [7:0] v = a + g;
      if (g == 1) begin : odd
        initial #2 $display("%m sees g=%0d", g);
      end
    end
  endgenerate

  function automatic integer fact(input integer n);
    fact = n <= 1 ? 1 : n * fact(n - 1);
  endfunction
  function [7:0] swap(input [7:0] v);
    swap = {v[3:0], v[7:4]};
  endfunction
  task add3(input [7:0] x, y, z, output [9:0] sum);
    sum = x + y + z;
  endtask

  reg [9:0] total;
  initial begin
    a = 8'h13;
    #3 $display("y0=%h y1=%h y2=%h inv=%b", y0, y1, y2, inv);
    $display("stage[2].v=%h u1.W=%0d", stage[2].v, u1.W);
    $display("fact(5)=%0d swap=%h", fact(5), swap(a));
    add3(8'd200, 8'd100, 8'd50, total);
    $display("total=%0d", total);
    r = top.u0.MAX;
    $display("r=%0d", r);
  end
endmodule
