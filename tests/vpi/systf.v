//@ check: vpi
//@ run: systf.c
// User system tasks and functions (IEEE 1364-2005 27.34, 26.6.19): registration,
// compiletf once per call in the design, sizetf once, calltf per execution, arguments
// read lazily, the returned value, a built-in name taken over (20.4).
`timescale 1ns/1ns
module systf;
  reg [7:0] r;
  integer i, n;
  real x;
  reg [39:0] wide;
  function integer side;
    input integer v;
    begin
      n = n + 1;
      side = v;
    end
  endfunction
  sub s1();
  sub s2();
  initial begin
    n = 0;
    r = 8'd5;
    $show(r, 3 + 4, "text", , x);
    i = $sum(1, 2, r);
    $display("sum=%0d", i);
    x = $half(5);
    $display("half=%g", x);
    wide = $unsigned(1'b1);
    $display("wide=%h", wide);
    i = $first(10, side(20));
    $display("first=%0d n=%0d", i, n);
    $sum(1, 1);
    repeat (2) #1 $show(r);
  end
endmodule
module sub;
  initial #3 $show(1);
endmodule
