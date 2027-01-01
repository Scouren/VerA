//@ args: --run
// Who starts first at time 0 (src/run/digital_stmt.cpp, orderProcesses), and which `always` runs then though nothing changes. The
// standard leaves the order open (IEEE 1364-2005 11.4.2); this is Verilator's (5.054). It printed the same lines, but where x is
// printed or left: its variables are 0 before they are set, so that `initial 1` says a=0 and the edge from x is not counted.
module top;
  reg a, clk, rst; reg up = 1, down = 0; reg [3:0] q; reg [3:0] c; reg seen;
  integer ahead = 0, behind = 0, posb = 0, posa = 0, late = 0, first = 0, edges = 0;
  // An `always @(...)` sees what an `initial` sets, before or behind it in the source.
  always @(a) ahead = ahead + 1;
  always @(posedge a) posb = posb + 1;
  // Any other `always` starts after the `initial` blocks, though it stands before them.
  always begin $display("always:    a=%b", a); seen = a; @(negedge a); end
  always begin @(a) late = late + 1; end
  initial begin $display("initial 1: a=%b up=%b", a, up); a = 1; end
  initial $display("initial 2: a=%b", a);
  always @(a) behind = behind + 1;
  always @(posedge a) posa = posa + 1;
  // The value of a declaration is no edge.
  always @(posedge up or negedge down) first = first + 1;
  // A reset that is over before the clock moves.
  always @(posedge clk or negedge rst) begin edges = edges + 1; if (!rst) q <= 0; else q <= q + 1; end
  always @(q) c = ~q;
  initial begin clk = 0; rst = 0; #3 rst = 1; end
  always #5 clk = ~clk;
  // Logic runs once if something that it reads has a value then: `always @*`, and a list that names all that the statement reads.
  wire one = 1; reg [2:0] three = 3; reg [3:0] star, none, list, part, turn, short, late_nb, count = 0; integer i;
  always @* star = one + 4;
  always @* none = 7;                 // it reads nothing, so nothing wakes it (9.7.5)
  always @(one) list = one + 4;
  always @(three[1:0]) part = three + 1;
  always @(three) for (i = 0; i < 3; i = i + 1) turn[i] = three[2 - i];
  always @(one) short = one + three;  // it reads `three` as well: it waits for a change
  always @(one) late_nb <= one + 4;   // `<=` is no logic
  always @(one) count = count + 1;    // nor is a count
  initial begin
    #1 $display("star=%b none=%b list=%b part=%b turn=%b short=%b late_nb=%b count=%0d", star, none, list, part, turn, short, late_nb, count);
    $display("@(a): %0d %0d  @(posedge a): %0d %0d  begin @(a): %0d  declared: %0d  seen=%b", ahead, behind, posb, posa, late, first, seen);
    $display("q=%b c=%b edges=%0d", q, c, edges);
    #11 $display("q=%b c=%b edges=%0d", q, c, edges);
    $finish;
  end
endmodule
