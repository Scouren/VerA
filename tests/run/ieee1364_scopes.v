//@ args: --run --std=1364-2005 -w
// IEEE 1364-2005: a defparam finds an instance of its own module before one of the same name
// above it, whatever is elaborated first (12.5, 12.8.2); a port expression with a parameter
// (12.3.2); a function that disables a block of another process (9.6.2); a module path onto an
// inout port (14.2.1); a decimal real with `_` in its exponent (3.5.2); $sscanf %v (17.2.4.3).
`timescale 1ns/1ns
module leaf #(parameter X = 1)(); endmodule
module mid(); defparam b.X = 7; leaf b(); defparam after.X = 9; leaf after(); endmodule
module sel(a[P:0]); parameter P = 1; input [3:0] a; endmodule
module pad(inout io, input d, input en);
  bufif1 (io, d, en);
  specify (d => io) = (3, 5); (en => io) = (1, 1, 2); endspecify
endmodule
module top;
  integer good, bad, n;
  reg d, en, other, oen, v;
  wire io;
  leaf b();
  mid m1();
  leaf after();
  wire [1:0] s2 = 2'b10;
  sel sl(s2);
  pad p(io, d, en);
  assign io = oen ? other : 1'bz;
  function stop(input a); begin disable loop; stop = a; end endfunction
  task check(input ok, input [8*8:1] name);
    if (ok === 1'b1) good = good + 1;
    else begin bad = bad + 1; $display("BAD %0s at %0t", name, $time); end
  endtask
  initial begin : loop
    n = 0;
    forever #10 n = n + 1;
  end
  initial begin
    good = 0; bad = 0; d = 0; en = 1; oen = 0; other = 0;
    #35 check(n == 3, "loop"); check(stop(1'b1), "function");
    #40 check(n == 3, "disabled");
    check(m1.b.X == 7 && b.X == 1, "defparam"); check(m1.after.X == 9 && after.X == 1, "defparam2");
    check(sl.a === 4'bzz10, "port sel");
    check(io === 1'b0, "pad 0"); d = 1; #2 check(io === 1'b0, "pad rise"); #2 check(io === 1'b1, "pad 1");
    en = 0; #1 check(io === 1'b1, "pad off"); #2 check(io === 1'bz, "pad z");
    oen = 1; #1 check(io === 1'b0, "outside"); oen = 0; #10 d = 0; en = 1; #4 check(io === 1'b0, "pad on");
    d = 1; #2 d = 0; #10 check(io === 1'b0, "pulse");
    check(1e-1_0 * 1e10 == 1.0, "exponent");
    n = $sscanf("StX We1 HiZ", "%v %*v %v", v, d); check(n == 2 && v === 1'bx && d === 1'bz, "scan v");
    $display("%0d good %0d bad", good, bad);
    $finish(0);
  end
endmodule
