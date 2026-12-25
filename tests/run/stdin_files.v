//@ args: --run --std=1364-2005 -w
//@ stdin: tests/run/inputs/stdin.txt
// IEEE 1364-2005 17.2.1: descriptor 32'h8000_0000 is the standard input, open from the start, and
// every function of 17.2.4 to 17.2.8 that takes a descriptor to read from takes it.
module t;
  localparam STDIN = 32'h8000_0000;
  integer a, b, n, c;
  reg [8*12:1] s;
  reg [640:1] why;
  reg [7:0] m[0:3];
  initial begin
    n = $fscanf(STDIN, "%d", a);            // stops at the blank after 12, which it gives back
    n = n + $fscanf(STDIN, "%d", b);
    $display("%0d values: %0d %0d", n, a, b);
    n = $fgets(s, STDIN);                   // the rest of that line: its newline
    $display("%0d %h eof %0d", n, s[8:1], $feof(STDIN) != 0);
    c = $fgetc(STDIN);
    $display("%c back %0d", c, $ungetc("J", STDIN));
    n = $fgets(s, STDIN);
    $display("%0d %0s", n, s[8*12:9]);
    n = $fread(m, STDIN);
    $display("%0d %c%c%c%c error %0d", n, m[0], m[1], m[2], m[3], $ferror(STDIN, why));
    $fclose(STDIN);                         // it stays open
    n = $fgets(s, STDIN);
    $display("%0d %0s eof %0d", n, s, $feof(STDIN) != 0);
    n = $fgets(s, STDIN);
    $display("%0d %0d", n, $fgetc(STDIN));
  end
endmodule
