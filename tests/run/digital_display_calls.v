//@ args: --run
// Calls that print, each executed several times with other values (IEEE 1364-2005 17.1, 17.2.2, 17.2.3): values that become x and z, a
// signed one that changes its sign, more than 64 bits, a real, a time under one $timeformat and then another; an operand that prints
// itself, with the same call; a format that a variable holds; the order of $write, $fwrite to the standard output and $strobe.
`timescale 1ns/100ps
module leaf(input [3:0] v);
  always @(v) if ($time > 0) $display("%m %b %v", v, v[0]);
endmodule
module top;
  reg signed [6:0] s; reg [69:0] w; reg [2:0] few; real x; integer i; reg [8*8:1] name, form; reg [8*40:1] line;
  leaf one(few), two(~few);
  function automatic [7:0] twice(input [7:0] n);
    begin
      if (n < 3) $write("<%0d:%h>", n, twice(n + 1));
      twice = 2 * n;
    end
  endfunction
  initial begin
    for (i = 0; i < 4; i = i + 1) begin
      #(i + 0.5);
      case (i)
        0: begin s = -5; w = 70'd912345678901234567890; few = 5; x = 1.5; name = "ab"; form = "%0d|%4h"; end
        1: begin s = 63; w = 70'h2x_0000_0000_zzzz_0000; few = 3'b1x0; x = -0.25; name = "c"; form = "%h"; $timeformat(-9, 1, " ns", 9); end
        2: begin s = -64; w = {70{1'bz}}; few = 3'bzz1; x = 1e20; name = ""; form = "%b-%o"; end
        3: begin s = 7'bx; w = -70'd1; few = 0; x = 0; name = "12345678"; form = "none"; $timeformat(-12, 0, "p", 0); end
      endcase
      $strobe("last %0d %t", i, $realtime);
      $display("[%d] [%0d] [%5d] [%05d] [%h] [%0h] [%o] [%b]", s, s, s, s, s, s, s, s);
      $display("[%d] [%0d] [%h] [%0h] [%0o]", w, w, w, w, w,, few, "%0b", few);
      $write("%s|%0s|%8s|%c|%e|%0.2f|%g ", name, name, name, name, x, x, x);
      $fwrite(1, "%t %0t %t\n", $time, $realtime, few);
      $displayh(s,, w[69:60], " ", x);
      $display("%0d", twice(1));
      $sformat(line, form, few, s); $display("%0s;", line);
      $swrite(line, few, "%d", s); $fdisplay(32'h8000_0001, "%0s;", line);
    end
    #1 $finish(0);
  end
endmodule
