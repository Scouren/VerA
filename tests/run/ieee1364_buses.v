//@ args: --run --std=1364-2005
// Several drivers of one inout bus, on several levels of the hierarchy, of several strengths:
// every module sees the value and the strength that 7.9 and 7.10 of IEEE 1364-2005 combine.
module drv_strong(inout p, input d, e); bufif1 (p, d, e); endmodule
module drv_pull(inout p, input d, e); bufif1 (pull1, pull0) (p, d, e); endmodule
module drv_weak(inout p, input d, e); bufif1 (weak1, weak0) (p, d, e); endmodule
module block(inout [1:0] io, input [2:0] d, e);
  wire inner;
  drv_strong s(io[1], d[2], e[2]);
  drv_pull u(io[1], d[1], e[1]);
  deep dp(.w(io[1]), .d(d[0]), .e(e[0]));
  tran (io[0], inner);                // a pass switch keeps the strength
  drv_pull t(inner, d[1], e[1]);
endmodule
module deep(inout w, input d, e); drv_weak k(w, d, e); endmodule
module top;
  integer good, bad;
  reg [2:0] d, e, d2, e2;
  wire [1:0] bus;
  block b1(bus, d, e), b2(bus, d2, e2);
  reg [3*8:1] v;
  task check(input [8*6:1] what, input [3*8:1] want1, want0);
    begin
      $sformat(v, "%v", bus[1]);         one(what, v, want1);
      $sformat(v, "%v", b2.dp.w);        one(what, v, want1);
      $sformat(v, "%v", b1.dp.k.p);      one(what, v, want1);
      $sformat(v, "%v", bus[0]);         one(what, v, want0);
      $sformat(v, "%v", b2.inner);       one(what, v, want0);
    end
  endtask
  task one(input [8*6:1] what, input [3*8:1] got, want);
    if (got == want) good = good + 1;
    else begin bad = bad + 1; $display("BAD %0s: %s, not %s", what, got, want); end
  endtask
  initial begin
    good = 0; bad = 0;
    d = 0; e = 0; d2 = 0; e2 = 0;                 #1 check("off", "HiZ", "HiZ");
    d = 3'b001; e = 3'b001;                       #1 check("weak1", "We1", "HiZ");
    d2 = 3'b000; e2 = 3'b001;                     #1 check("weakX", "WeX", "HiZ");
    d2 = 3'b010; e2 = 3'b010;                     #1 check("pull1", "Pu1", "Pu1");
    d = 3'b000; e = 3'b011;                       #1 check("pullX", "PuX", "PuX");
    e = 3'b111; d = 3'b000;                       #1 check("str0", "St0", "PuX");
    e2 = 3'b100; d2 = 3'b100;                     #1 check("strX", "StX", "Pu0");
    e = 3'b010;                                   #1 check("str1", "St1", "Pu0");
    // An unknown enable: strong 1 or nothing (StH) over pull 0: from pull 0 to strong 1.
    e2 = 3'bx00;                                  #1 check("StH", "56X", "Pu0");
    e = 3'b001; d = 3'b000;                       #1 check("StHwe", "36X", "HiZ");
    e = 3'b000;                                   #1 check("StH0", "StH", "HiZ");
    $display("%0d good %0d bad", good, bad);
  end
endmodule
