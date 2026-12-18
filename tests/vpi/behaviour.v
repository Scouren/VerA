//@ check: vpi
//@ run: behaviour.c
// Processes and statements (IEEE 1364-2005 26.6.27-26.6.38) and value changes of an
// array (27.33.1).
`timescale 1ns/1ns
module behaviour;
  reg [3:0] a, b;
  reg [7:0] mem [0:3];
  integer i;
  wire w;
  assign w = a[0] & b[0];
  initial begin
    a = 4'd9;
    b <= #2 a;
    #5 if (a == 9) b = 1; else b = 2;
    if (b) a = 0;
    case (a)
      0: b = 3;
      default: b = 4;
    endcase
    for (i = 0; i < 2; i = i + 1) mem[i] = i;
    while (i > 0) i = i - 1;
    repeat (2) @(posedge w) a = a + 1;
    begin : named
      force a = 1;
      release a;
    end
  end
  always @(a) b = a;
  reg [3:0] q;
  initial q = repeat (2) @(posedge w or negedge w) a;
endmodule
