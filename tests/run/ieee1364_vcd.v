//@ args: --run --std=1364-2005
// IEEE 1364-2005 18.1 and 18.2: the four-state dump, read back and printed. By the rules: values in
// their shortest form (Table 18-2: b0x0, bz, bx), reals as %.16g, supply and tri nets under their
// type and uwire as wire, no memories, nets of an escaped name without the backslash; an event
// only where it is triggered, also when a checkpoint is made after it in the same step; x for all
// but reals in $dumpoff, and nothing until $dumpon; the variables of `d` one level deep, of
// `d.l` all, and `d2.l.i` alone.
`timescale 10ns / 1ns
module leaf(input i); wire w = ~i; endmodule
module mid(input i); leaf l(i); reg m; initial m = 1; endmodule
module sub(input i);
  uwire uw = i; tri1 pu; supply0 gnd; wire [0:0] one = i; reg [0:7] up; reg \a+b ;
  real x; realtime rt; integer n; time t; event e; reg [3:0] mem[0:3]; reg [7:0] v;
  task tk; reg [1:0] loc; loc = 2; endtask
  initial begin : nb
    integer k;
    k = 3; mem[0] = 1; \a+b = 1; up = 8'h0f; x = 0.1; n = -1; t = 5; v = 8'b00x01010; -> e;
    #1 v = 8'bz; x = 1.0 / 3; -> e;
    #1 -> e; $dumpall;
    #1 $dumpoff; -> e; v = 1;
    #1 v = 8'bx10; tk;
    #1 $dumpon;
    #1 v = 8'bzx0; n = 8; -> e; #0 v = 8'b0x10; -> e;
    #1 $dumpoff; $dumpoff;
    #1 $dumpon; $dumpon;
  end
endmodule
module top;
  reg r;
  reg [7:0] line;
  reg [8*200:1] text, file;
  integer fd, c, n;
  mid d(r); mid d2(r); sub s(r);
  initial begin
    file = "ieee1364_vcd.out";
    $dumpfile(file);
    $dumpvars(0, s, d2.l.i);
    $dumpvars(1, d);
    $dumpvars(2, d.l);
    r = 0;
    #1 r = 1;
    #1 r = 0;
    #10 $dumpflush;
    #1 fd = $fopen("ieee1364_vcd.out", "r");
    n = 0;
    while ($fgets(text, fd)) begin
      n = n + 1;
      if (n > 2) $write("%0s", text);
    end
  end
endmodule
