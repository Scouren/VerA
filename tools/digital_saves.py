"""Designs for digital_fuzz.py --save: what a run keeps beside its variables, a few of each kind in one design: open files,
monitors, seeds, forces, charge, switches, primitives, module paths, timing checks, SDF, queues, logic arrays, threads that
wait in every way, strings, extended dumps. Every part goes on for about 400 time units and prints as it goes."""
import random

UDP = """primitive ff_(q, c, d); output q; reg q; input c, d; initial q = 1'b0;
  table r 0 : ? : 0; r 1 : ? : 1; f ? : ? : -; ? * : ? : -; endtable
endprimitive
"""
CELL = """module cell_(output q, input a, input b);
  wire n; nand #(2, 3) (n, a, b); not (q, n);
  specify (a => q) = (3, 4); (b *> q) = 5; specparam p = 2; endspecify
endmodule
module reg_(output reg q, input c, input d);
  reg bad; initial bad = 0;
  always @(posedge c) q <= d;
  always @(bad) $display("%0t notified", $time);
  specify $setup(d, posedge c, 3, bad); $hold(posedge c, d, 2, bad); $width(posedge c, 4, 0, bad); $period(posedge c, 6, bad); (c => q) = (2, 1); endspecify
endmodule
"""
SDF = """(DELAYFILE (SDFVERSION "3.0") (TIMESCALE 1ns)
  (CELL (CELLTYPE "cell_") (INSTANCE u1) (DELAY (ABSOLUTE (IOPATH a q (6) (7)) (IOPATH b q (2) (1)))))
  (CELL (CELLTYPE "reg_") (INSTANCE u2) (DELAY (ABSOLUTE (IOPATH c q (4) (5)))) (TIMINGCHECK (SETUP d (posedge c) (5)))))
"""

PARTS = {
    "files": """
  integer out, more, in, rw, c1, at; reg [8*30:1] line; initial begin
    out = $fopen("s_w.txt", "w"); more = $fopen("s_m.txt");
    $fdisplay(out, "first"); repeat ({n}) begin #{d} $fdisplay(out, "%0t line %0d", $time, $random % 100); $fwrite(more | 1, "both %0t\\n", $time); end
    $fclose(out); out = $fopen("s_w.txt", "a"); $fdisplay(out, "appended"); #{e} $fdisplay(out, "%0d", $ftell(out));
    $fclose(out); in = $fopen("s_w.txt", "r"); rw = $fopen("s_rw.txt", "w+");
    while ($fgets(line, in)) begin c1 = $fgetc(in); if (c1 != -1) c1 = $ungetc(c1, in); #{d} $fwrite(rw, "%0s|", line); $display("%0t read %0s at %0d next %0d eof %0d", $time, line, $ftell(in), c1, $feof(in)); end
    at = $fseek(rw, 3, 0); #{e} c1 = $fgetc(rw); $display("%0t %c %0d", $time, c1, $ftell(rw)); end""",
    "monitor": """
  reg [7:0] m; integer mf; initial begin m = {n}; $monitor("%0t m %d %b", $time, m, mon_w); mf = $fopen("s_mon.txt", "w"); $fmonitor(mf, "%0t %h", $time, m);
    repeat ({n}) #{d} m = m * 5 + 1; $monitoroff; #{e} m = ~m; #3 $monitoron; repeat (5) #{d} begin m = m + 3; $strobe("%0t strobe %d", $time, m); end end
  wire mon_w = ^m;""",
    "seeds": """
  integer s1; initial begin s1 = {n}; repeat (12) #{e} $display("%0t %0d %0d %0d %0d", $time, $random, $random(s1), $dist_uniform(s1, 1, 50), $dist_normal(s1, 10, 3)); end""",
    "force": """
  reg [3:0] fr; wire [3:0] fw; reg fe; assign fw = fe ? fr : 4'bz; pullup (fw[0]);
  initial begin fr = 1; fe = 1; repeat (20) #{d} begin fr = fr + 3; fe = ~fe; end end
  initial begin #{e} force fw[2:1] = fr[1:0]; force fr = 9; #{d} $display("%0t %b %b", $time, fr, fw); release fr; #{e} release fw; assign fr = {{fe, 3'b101}}; #{d} $display("%0t %b %b", $time, fr, fw); deassign fr; end
  always @(fw) $display("%0t fw %b", $time, fw);""",
    "charge": """
  trireg (large) #(0, 0, {e}) cap; reg cd, ce; bufif1 #(1, 2, 1) (cap, cd, ce); wire #(2, 3) lag = cap;
  initial begin cd = 1; ce = 0; repeat (16) #{d} begin ce = ~ce; if (ce) cd = ~cd; end end
  always @(cap or lag) $display("%0t cap %b lag %b", $time, cap, lag);""",
    "switch": """
  wire sa, sb, sc; reg [1:0] sg; reg sd; assign (weak0, weak1) sa = 1'b0; assign (strong0, pull1) sc = sd; tranif1 #1 (sa, sb, sg[0]); rtran (sb, sc); nmos #(1, 2) (sb, sd, sg[1]); supply0 gnd; tri1 pu;
  bufif0 (highz0, pull1) (pu, sd, sg[0]);
  initial begin sg = 0; sd = 1; repeat (22) #{d} begin sg = sg + 1; if (sg == 2) sd = ~sd; end end
  initial repeat (30) #{e} $display("%0t %v %v %v %v", $time, sa, sb, sc, pu);""",
    "udp": """
  reg uc, ud; wire uq, uq2; ff_ #(2, 3) (uq, uc, ud); ff_ (uq2, uc, uq);
  initial begin uc = 0; ud = 0; forever #{d} begin uc = ~uc; if (uc) ud = ud ^ uq2 ^ 1; if ($time > 300) uc = 1'bx; end end
  always @(uq or uq2) $display("%0t uq %b %b", $time, uq, uq2);""",
    "paths": """
  reg pa, pb, pc; wire pq, pr; cell_ u1(pq, pa, pb); reg_ u2(pr, pc, pq); {sdf}
  initial begin pa = 0; pb = 1; pc = 0; repeat (40) begin #{d} pa = ~pa; #1 pb = pa ^ pq; #2 pc = ~pc; end end
  always @(pq or pr) $display("%0t pq %b pr %b", $time, pq, pr);""",
    "queues": """
  integer qs, qj, qi, qn; initial begin $q_initialize(4, 1, 6, qs); qi = {n}; repeat (15) #{d} begin $q_add(4, qi, $time, qs); qi = qi + 1; if (qi % 3 == 0) begin $q_remove(4, qj, qn, qs); $display("%0t job %0d %0d %0d", $time, qj, qn, qs); end $q_exam(4, 5, qn, qs); $display("%0t wait %0d", $time, qn); end end""",
    "pla": """
  reg [1:3] am[1:2]; reg [1:3] ai; reg [1:2] ao; initial begin am[1] = 3'b110; am[2] = 3'b011; ai = 0; $async$and$array(am, ai, ao); repeat (16) #{d} ai = ai + 1; end
  always @(ao) $display("%0t pla %b", $time, ao);""",
    "waits": """
  event e1; event e2[0:2]; reg [3:0] w1; real r1; integer k1; reg wc; initial begin wc = 0; forever #{d} wc = ~wc; end
  initial begin w1 = 0; r1 = 0.5; repeat (30) begin #{d} w1 = w1 + 1; r1 = r1 * 1.25; if (w1[1]) -> e1; -> e2[w1 % 3]; end end
  always @(e1) $display("%0t e1", $time);
  initial begin k1 = 1; repeat (9) begin @(e2[k1]) $display("%0t e2 %0d", $time, k1); k1 = (k1 + 1) % 3; end end
  initial repeat (4) begin wait (w1 == 7); $display("%0t seven %g", $time, r1); wait (w1 != 7); end
  always @(r1) if (r1 > 50) $display("%0t r1 %g", $time, r1);
  reg [3:0] l1, l2; initial begin l2 = 0; repeat (6) begin l1 <= repeat (3) @(posedge wc) w1; l2 = #{d} w1 + 1; l1 <= #{e} ~l2; @(l1); $display("%0t l %h %h", $time, l1, l2); end end""",
    "threads": """
  task automatic climb(input integer n, output integer r); integer here; begin here = n * 2; #{d} if (n > 0) climb(n - 1, r); else r = 0; #1 r = r + here; $display("%0t climb %0d %0d", $time, n, r); end endtask
  function automatic integer fact(input integer n); fact = n < 2 ? 1 : n * fact(n - 1); endfunction
  integer tr, tk; initial begin climb({n}, tr); $display("%0t climbed %0d %0d", $time, tr, fact(6)); end
  initial begin : outer fork : f1 begin #{e} $display("%0t a", $time); fork #{d} $display("%0t aa", $time); begin : inner repeat (50) #2 tk = tk + 1; $display("BAD"); end join $display("%0t joined", $time); end begin #50 disable inner; end repeat (3) #{d} $display("%0t b", $time); join $display("%0t all %0d", $time, tk); end
  initial tk = 0;""",
    "strings": """
  reg [8*20:1] sv; integer sn; initial begin sv = "begin"; repeat (8) #{e} begin $sformat(sv, "%0s%0d", sv, $time % 10); $display("%0t %0s", $time, sv); end end""",
    "ports": """
  reg xa, xc; wire xq; reg_ x1(xq, xc, xa); initial $dumpports(x1, "s_p.evcd"); initial begin xa = 0; xc = 0; repeat (40) begin #{d} xc = ~xc; if (xc) xa = ~xa; end end""",
}


def source(seed):
    r = random.Random(seed)
    names = [n for n in PARTS if r.random() < 0.4] or [r.choice(list(PARTS))]
    r.shuffle(names)
    body = "".join(PARTS[n].format(n=r.randrange(2, 7), d=r.randrange(3, 12), e=r.randrange(9, 40), sdf="initial $sdf_annotate(\"s.sdf\", top);" if r.random() < 0.6 else "")
                   for n in names)
    # (the file of delays is the design's own work, before anybody asks for it)
    lines = [line.replace('"', '\\"') for line in SDF.strip().split("\n")]
    sdf = "".join(f'$fdisplay(f, "%s", "{line}"); ' for line in lines)
    write = f'  integer f; initial begin f = $fopen("s.sdf", "w"); {sdf}$fclose(f); end\n' if "sdf_annotate" in body else ""
    body = body.replace('initial $sdf_annotate', 'initial #0 $sdf_annotate')
    return f"`timescale 1ns/1ns\n{UDP}{CELL}module top;\n{write}{body}\n  initial #430 $finish;\nendmodule\n"
