//@ args: --run --std=1364-2005
// What a run keeps beside its variables, in one design (the parts of tools/digital_saves.py): threads in forks, in automatic tasks and at every
// kind of wait, forces, charge, switches, primitives, module paths, timing checks, monitors, seeds, queues, a logic array. It is saved on its way, and
// at the end goes on from there once more: everything behind "saved" comes twice, the same.
`timescale 1ns/1ns
primitive ff_(q, c, d); output q; reg q; input c, d; initial q = 1'b0;
  table r 0 : ? : 0; r 1 : ? : 1; f ? : ? : -; ? * : ? : -; endtable
endprimitive
module cell_(output q, input a, input b);
  wire n; nand #(2, 3) (n, a, b); not (q, n);
  specify (a => q) = (3, 4); (b *> q) = 5; specparam p = 2; endspecify
endmodule
module reg_(output reg q, input c, input d);
  reg bad; initial bad = 0;
  always @(posedge c) q <= d;
  always @(bad) $display("%0t notified", $time);
  specify $setup(d, posedge c, 3, bad); $hold(posedge c, d, 2, bad); $width(posedge c, 4, 0, bad); $period(posedge c, 6, bad); (c => q) = (2, 1); endspecify
endmodule
module top;
  task automatic climb(input integer n, output integer r); integer here; begin here = n * 2; #7 if (n > 0) climb(n - 1, r); else r = 0; #1 r = r + here; $display("%0t climb %0d %0d", $time, n, r); end endtask
  function automatic integer fact(input integer n); fact = n < 2 ? 1 : n * fact(n - 1); endfunction
  integer tr, tk; initial begin climb(3, tr); $display("%0t climbed %0d %0d", $time, tr, fact(6)); end
  initial begin : outer fork : f1 begin #19 $display("%0t a", $time); fork #7 $display("%0t aa", $time); begin : inner repeat (50) #2 tk = tk + 1; $display("BAD"); end join $display("%0t joined", $time); end begin #50 disable inner; end repeat (3) #7 $display("%0t b", $time); join $display("%0t all %0d", $time, tk); end
  initial tk = 0;
  event e1; event e2[0:2]; reg [3:0] w1; real r1; integer k1; reg wc; initial begin wc = 0; forever #7 wc = ~wc; end
  initial begin w1 = 0; r1 = 0.5; repeat (30) begin #7 w1 = w1 + 1; r1 = r1 * 1.25; if (w1[1]) -> e1; -> e2[w1 % 3]; end end
  always @(e1) $display("%0t e1", $time);
  initial begin k1 = 1; repeat (9) begin @(e2[k1]) $display("%0t e2 %0d", $time, k1); k1 = (k1 + 1) % 3; end end
  initial repeat (4) begin wait (w1 == 7); $display("%0t seven %g", $time, r1); wait (w1 != 7); end
  always @(r1) if (r1 > 50) $display("%0t r1 %g", $time, r1);
  reg [3:0] l1, l2; initial begin l2 = 0; repeat (6) begin l1 <= repeat (3) @(posedge wc) w1; l2 = #7 w1 + 1; l1 <= #19 ~l2; @(l1); $display("%0t l %h %h", $time, l1, l2); end end
  reg [3:0] fr; wire [3:0] fw; reg fe; assign fw = fe ? fr : 4'bz; pullup (fw[0]);
  initial begin fr = 1; fe = 1; repeat (20) #7 begin fr = fr + 3; fe = ~fe; end end
  initial begin #19 force fw[2:1] = fr[1:0]; force fr = 9; #7 $display("%0t %b %b", $time, fr, fw); release fr; #19 release fw; assign fr = {fe, 3'b101}; #7 $display("%0t %b %b", $time, fr, fw); deassign fr; end
  always @(fw) $display("%0t fw %b", $time, fw);
  trireg (large) #(0, 0, 19) cap; reg cd, ce; bufif1 #(1, 2, 1) (cap, cd, ce); wire #(2, 3) lag = cap;
  initial begin cd = 1; ce = 0; repeat (16) #7 begin ce = ~ce; if (ce) cd = ~cd; end end
  always @(cap or lag) $display("%0t cap %b lag %b", $time, cap, lag);
  wire sa, sb, sc; reg [1:0] sg; reg sd; assign (weak0, weak1) sa = 1'b0; assign (strong0, pull1) sc = sd; tranif1 #1 (sa, sb, sg[0]); rtran (sb, sc); nmos #(1, 2) (sb, sd, sg[1]); supply0 gnd; tri1 pu;
  bufif0 (highz0, pull1) (pu, sd, sg[0]);
  initial begin sg = 0; sd = 1; repeat (22) #7 begin sg = sg + 1; if (sg == 2) sd = ~sd; end end
  initial repeat (30) #19 $display("%0t %v %v %v %v", $time, sa, sb, sc, pu);
  reg uc, ud; wire uq, uq2; ff_ #(2, 3) (uq, uc, ud); ff_ (uq2, uc, uq);
  initial begin uc = 0; ud = 0; forever #7 begin uc = ~uc; if (uc) ud = ud ^ uq2 ^ 1; if ($time > 300) uc = 1'bx; end end
  always @(uq or uq2) $display("%0t uq %b %b", $time, uq, uq2);
  reg pa, pb, pc; wire pq, pr; cell_ u1(pq, pa, pb); reg_ u2(pr, pc, pq); 
  initial begin pa = 0; pb = 1; pc = 0; repeat (40) begin #7 pa = ~pa; #1 pb = pa ^ pq; #2 pc = ~pc; end end
  always @(pq or pr) $display("%0t pq %b pr %b", $time, pq, pr);
  reg [7:0] m; integer mf; initial begin m = 3; $monitor("%0t m %d %b", $time, m, mon_w); mf = $fopen("ieee1364_save_state.txt", "w"); $fmonitor(mf, "%0t %h", $time, m);
    repeat (3) #7 m = m * 5 + 1; $monitoroff; #19 m = ~m; #3 $monitoron; repeat (5) #7 begin m = m + 3; $strobe("%0t strobe %d", $time, m); end end
  wire mon_w = ^m;
  integer s1; initial begin s1 = 3; repeat (12) #19 $display("%0t %0d %0d %0d %0d", $time, $random, $random(s1), $dist_uniform(s1, 1, 50), $dist_normal(s1, 10, 3)); end
  integer qs, qj, qi, qn; initial begin $q_initialize(4, 1, 6, qs); qi = 3; repeat (15) #7 begin $q_add(4, qi, $time, qs); qi = qi + 1; if (qi % 3 == 0) begin $q_remove(4, qj, qn, qs); $display("%0t job %0d %0d %0d", $time, qj, qn, qs); end $q_exam(4, 5, qn, qs); $display("%0t wait %0d", $time, qn); end end
  reg [1:3] am[1:2]; reg [1:3] ai; reg [1:2] ao; initial begin am[1] = 3'b110; am[2] = 3'b011; ai = 0; $async$and$array(am, ai, ao); repeat (16) #7 ai = ai + 1; end
  always @(ao) $display("%0t pla %b", $time, ao);
  reg [8*20:1] sv; integer sn; initial begin sv = "begin"; repeat (8) #19 begin $sformat(sv, "%0s%0d", sv, $time % 10); $display("%0t %0s", $time, sv); end end
endmodule
module saves;
  integer mark, n;
  reg [8:1] line;
  initial begin
    #207 $save("ieee1364_save_state.state");
    $display("%0t saved", $time);
    #200 mark = $fopen("ieee1364_save_state.mark", "r");
    n = mark ? $fgets(line, mark) : 0;
    mark = $fopen("ieee1364_save_state.mark", "w");  // (empty for the next run)
    if (n == 0) begin
      $fdisplay(mark, "1");
      $fclose(mark);
      $restart("ieee1364_save_state.state");
    end
    $finish(0);
  end
endmodule
