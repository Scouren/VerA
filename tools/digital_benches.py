#!/usr/bin/env python3
"""Small designs under test benches of several processes, at random (tools/digital_fuzz.py --kind benches).

    tools/digital_benches.py SEED

The benches are full of races on purpose: a compiled program must take them in the order in which
`vamsc --run` does. They aim at src/backend/digital_fuse.h (the threads of a bench as one function)
and at the loops with the kernels in them: clocks from `always`, `forever` and loops, two of them that
meet; stimulus with = and <=, from $random with and without a seed, x now and then; checkers at either edge; event controls
with several items; waits, for outputs of the design too; tasks with delays and events in them, from several threads at once;
memories of the bench; loops in loops; `fork` in each other and in tasks, named events, blocks and tasks that are disabled from within, by a
branch, or by another thread; $display every so often, a watchdog.
"""
import random
import sys


class Bench:
    def __init__(self, seed):
        self.r = random.Random(seed)
        r = self.r
        self.clocks = ["clk"] + (["clk2"] if r.random() < 0.35 else [])
        self.gate = r.random() < 0.35          # the design gates its clock with an input
        self.divide = r.random() < 0.3         # ... or divides it
        self.x = r.random() < 0.25             # x and z on the inputs, and a memory without first values
        self.vars = [("a", 32), ("b", 8), ("en", 1), ("rst", 1)]
        self.tasks = r.random() < 0.5
        self.forks = r.random() < 0.5
        self.blocks = 0
        self.own = [("sum", 32), ("n", 32), ("t", 16), ("flag", 1)]

    def pick(self, *a):
        return self.r.choice(a)

    def expr(self, w, depth=2, derived=True):
        r = self.r
        if depth == 0 or r.random() < 0.2:
            c = [x for x in self.vars + self.own] + ([("q", 32), ("p", 8), ("z", 1)] * 2 if derived else [])
            n, nw = r.choice(c)
            if r.random() < 0.15:
                return f"{w}'d{r.getrandbits(min(w, 16))}"
            return n if nw >= w or r.random() < 0.5 else f"{{{n}, {n}}}"
        a, b = self.expr(w, depth - 1, derived), self.expr(w, depth - 1, derived)
        k = r.random()
        if k < 0.6:
            return f"({a} {r.choice(['+', '-', '^', '&', '|', '*'])} {b})"
        if k < 0.75:
            return f"({self.expr(1, 0, derived)} ? {a} : {b})"
        if k < 0.85:
            return f"({a} {r.choice(['<<', '>>'])} {r.randrange(1, 5)})"
        return f"({a} {r.choice(['==', '<', '!=', '&&', '||'])} {b})"

    def drive(self, op="="):
        r = self.r
        n, w = r.choice(self.vars[:3] if r.random() < 0.95 else self.vars)
        if n == "rst":
            return f"rst {op} {self.pick('0', '0', '1', '~rst & flag')};"
        k = r.random()
        if op == "=" and k < 0.35:
            draw = self.pick("$random", "$random(seed)", "$random(seed)", "{$random, $random}", "($random(seed) >> 3) ^ b", "$random & 32'hff")
            return f"{n} = {draw};"
        if k < 0.39 and self.x:
            return f"{n} {op} {self.pick(chr(39) + 'bx', str(w) + chr(39) + 'bz', str(w) + chr(39) + 'bx')};"
        return f"{n} {op} {self.expr(w)};"

    def note(self):
        if self.tasks and self.r.random() < 0.3:
            return self.pick("ref[n[3:0]] = q;", "ref[t[4:0]] = ref[n[3:0]] + p;", "sum = sum ^ ref[n[3:0] - 4'd1];", "if (ref[p[3:0]] !== q) t = t + 1;", "ref[n[3:0]] = q; n = n + 1;", "ref[q] = 1;")
        return self.pick("sum = {sum[30:0], sum[31]} ^ q;", "sum = sum + q;", "if (q !== 32'bx) sum = sum ^ {p, q[23:0]};", "n = n + 1;", "t = t + {15'd0, z};", "flag = ~flag;", "flag = n[1];",
                         "case (n[1:0]) 0: sum = sum + 1; 1: t = t ^ 16'h55; 2: ; default: flag = z; endcase", "if (^q === 1'bx) t = t + 1; else sum = sum + p;")

    def show(self):
        return f'if (n % {self.r.randrange(5, 40)} == 1) $display("%0t {self.pick("s", "u", "v")} %h %h %b %h", $time, sum, q, z, t);'

    def edge(self):
        r = self.r
        c = r.choice(self.clocks)
        k = r.random()
        if k < 0.45:
            return f"@(posedge {c})"
        if k < 0.8:
            return f"@(negedge {c})"
        if k < 0.86:
            return f"@({c})"
        if k < 0.92:
            return f"@(posedge {c} or negedge {self.pick('en', 'rst', 'flag')})"
        return f"@({self.pick('flag', 'b', 'a or b', 'posedge en')} or {self.pick('posedge', 'negedge')} {c})"

    def fork(self, depth=0):
        r = self.r
        self.blocks += 1
        name = f"f{self.blocks}"
        k = r.random()
        if k < 0.3:      # whichever comes first
            return f"fork : {name} begin {self.edge()}; {self.note()} disable {name}; end begin #{r.randrange(1, 30)} {self.note()} disable {name}; end join"
        if k < 0.45:     # a block that somebody else may end
            self.open = getattr(self, "open", []) + [name]
            return f"begin : {name} {self.some(2, True)} {self.note()} end"
        if k < 0.6:
            return f"begin : {name} repeat ({r.randrange(2, 6)}) begin {self.edge()}; if ({self.expr(1)}) disable {name}; {self.note()} end flag = ~flag; end"
        inner = lambda: self.fork(depth + 1) if depth < 1 and r.random() < 0.3 else self.some(r.randrange(1, 3), True)
        ends = f" if (flag) disable {name};" if r.random() < 0.3 else ""
        return f"fork{' : ' + name if ends else ''} " + " ".join(f"begin {inner()} {self.note()}{ends if i == 0 else ''} end" for i in range(r.randrange(1, 4))) + " join"

    def event(self):
        opened = getattr(self, "open", [])
        if opened and self.r.random() < 0.3:
            return f"disable {self.r.choice(opened)};"
        return self.pick("-> ev;", "-> ev;", "-> ev2;", "@(ev);", "@(ev2 or posedge clk);", "@(ev or ev2);")

    def some(self, n, inside=False):
        r, out = self.r, []
        for _ in range(n):
            k = r.random()
            if inside and self.forks and r.random() < 0.3:
                out.append(self.fork() if self.blocks < 8 and r.random() < 0.6 else self.event())
            elif self.forks and r.random() < 0.05:
                out.append(self.pick("-> ev;", "-> ev2;"))
            elif k < 0.35:
                out.append(self.drive())
            elif k < 0.75:
                out.append(self.note())
            elif k < 0.82:
                out.append(self.show())
            elif k < 0.9:
                out.append(f"if ({self.expr(1)}) begin {self.drive()} {self.note()} end")
            elif inside and self.tasks and r.random() < 0.5:
                out.append(self.pick("send(a, n[2:0]);", "send($random(seed), 2);", "tick;", "tick; tick;", "get(t);", "get(sum[15:0]);", "@(posedge z);", "wait (p[1:0] != 0);", "@(q);", "add(sum, b, sum);"))
            elif inside:
                out.append(self.pick(f"#{r.randrange(1, 9)};", self.edge() + ";"))
            else:
                out.append(self.drive("<="))
        return " ".join(out)

    def dut(self):
        r = self.r
        t = ["module dut(input clk, input rst, input en, input [31:0] a, input [7:0] b, output [31:0] q, output reg [7:0] p, output z);",
             "  reg [31:0] s, u; reg [3:0] c; reg [7:0] m [0:15]; reg k; integer i;"]
        t.append("  wire g = clk & en;" if self.gate else "  wire g = clk;" if r.random() < 0.3 else "")
        g = "g" if t[-1] else "clk"
        if not self.x:
            t.append("  initial for (i = 0; i < 16; i = i + 1) m[i] = i * 7;")
        if self.divide:
            t.append("  reg d; initial d = 0; always @(posedge clk) d <= ~d;")
            g2 = "d"
        else:
            g2 = r.choice([g, "clk"])
        arst = r.random() < 0.25
        t.append(f"  always @({r.choice(['posedge', 'posedge', 'negedge'])} {g}{' or posedge rst' if arst else ''}) if (rst) begin s <= {r.getrandbits(31)}; c <= 0; k <= 0; end")
        t.append(f"    else begin c <= c + 1; if ({self.pick('en', 'b[0]', 'c[0]', '1')}) s <= {self.pick('{s[30:0], s[31]} ^ a', 's + a * 3', 's ^ {4{b}}', 's + u + 1')}; k <= {self.pick('^a', 's[3] & b[1]', '~k')}; end")
        t.append(f"  always @({r.choice(['posedge', 'negedge'])} {g2}) if (rst) begin u <= 5; p <= 0; end else begin u <= {self.pick('u + s', 'u ^ (s >> 3)', '{u, 1' + chr(39) + 'b0} + b', 'a')};")
        t.append(f"    if (c[1]) m[c] <= {self.pick('b', 's[7:0]', 'p + 1')}; p <= {self.pick('m[b[3:0]]', 'm[c]', 'p ^ b', 's[15:8]')}; end")
        t.append(f"  assign q = {self.pick('s ^ u', 's', '(en ? s : u) + a', '{s[15:0], p, b}', 's + {28' + chr(39) + 'd0, c}')};")
        t.append(f"  assign z = {self.pick('k', 'k ^ en', '^s', 'c == b[3:0]')};")
        return "\n".join(t + ["endmodule"])

    def source(self):
        r = self.r
        t = [self.dut(), "module top;", "  reg clk, clk2, rst, en, flag; reg [31:0] a, sum; reg [7:0] b; reg [15:0] t; integer n, seed, i, j; event ev, ev2;", "  wire [31:0] q; wire [7:0] p; wire z;"]
        t.append(f"  dut u(.clk({self.clocks[-1] if r.random() < 0.3 else 'clk'}), .rst(rst), .en(en), .a(a), .b(b), .q(q), .p(p), .z(z));")
        if r.random() < 0.3:
            t.append("  wire [31:0] q2; wire [7:0] p2; wire z2; dut v(.clk(clk), .rst(rst), .en(1'b1), .a(~a), .b(b), .q(q2), .p(p2), .z(z2));")
        if self.tasks:
            c = self.clocks[-1]
            t.append("  reg [31:0] ref [0:15]; initial for (j = 0; j < 16; j = j + 1) ref[j] = j;")
            t.append(f"  task tick; {self.pick('@(posedge clk);', '#3;', 'begin @(negedge clk); #1; end', f'@({c}) flag = ~flag;')} endtask")
            t.append(f"  task send(input [31:0] v, input [3:0] k); reg [3:0] i; begin a {self.pick('=', '<=')} v; for (i = 0; i < k; i = i + 1) begin tick; b = b + {self.pick('i', 'v[7:0]', '1')}; end {self.pick('', 'en = ~en;', 'if (v[0]) tick;')} end endtask")
            t.append(f"  task get(output [15:0] v); begin : body v = q[15:0]; {self.pick('#2', '@(negedge clk)', 'tick')}; {self.pick('', 'if (v[1]) disable body;')} v = v ^ q[31:16]; end endtask")
            if self.forks and r.random() < 0.5:
                t[-2] = f"  task send(input [31:0] v, input [3:0] k); begin fork begin a = v; tick; end begin #{r.randrange(1, 8)} b = b + k; end join {self.pick('', 'if (v[0]) disable send;', '-> ev;')} en = ~en; end endtask"
            t.append("  task add(input [31:0] x, input [7:0] y, output [31:0] z1); z1 = x + y; endtask")
        cycles, single = r.randrange(40, 160), r.random() < 0.3
        init = "clk = 0; clk2 = 0; rst = 1; en = 1; a = 0; b = 0; sum = 0; n = 0; t = 0; flag = 0; seed = " + str(r.randrange(1, 1000)) + ";"
        end = '$display("end %0t %h %h %h %b", $time, sum, q, p, t); $finish;'
        if single:   # one loop does everything
            body = self.some(r.randrange(1, 4))
            half = r.choice([5, 5, 3])
            t.append(f"  initial begin {init} repeat (4) begin #5 clk = 1; #5 clk = 0; end rst = 0;")
            t.append(f"    for (i = 0; i < {cycles}; i = i + 1) begin {self.drive()} #{half} clk = 1; {body if r.random() < 0.4 else ''} #{half} clk = 0; {body} n = n + 1; {self.show()} end {end} end")
            if r.random() < 0.5:
                t.append(f"  always {self.edge()} begin {self.some(1)} end")
        else:
            for c, half in zip(self.clocks, [5, r.choice([5, 7, 10, 3])]):
                k = r.random()
                if k < 0.6:
                    t.append(f"  always #{half} {c} = ~{c};")
                elif k < 0.8:
                    t.append(f"  initial forever begin #{half} {c} = 1; #{half} {c} = 0; end")
                else:
                    t.append(f"  initial begin #1; forever #{half} {c} <= ~{c}; end")
            t.append(f"  initial begin {init} repeat ({r.randrange(2, 5)}) {self.pick('@(posedge clk);', '@(negedge clk);', '#10;')} {self.pick('#1', '')} rst = 0;")
            loop = f"{self.edge()}; {self.pick('#1;', '', '')} {self.some(r.randrange(1, 4), True)} n = n + 1;"
            k = r.random()
            if k < 0.5:
                t.append(f"    repeat ({cycles}) begin {loop} end")
            elif k < 0.7:
                t.append(f"    for (i = 0; i < {cycles}; i = i + 1) begin {loop} end")
            else:
                t.append(f"    repeat ({cycles // 8 + 1}) begin repeat ({r.randrange(1, 9)}) begin {loop} end {self.show()} end")
            t.append(f"    #{r.randrange(1, 12)} {end} end")
            for _ in range(r.randrange(1, 4)):
                k = r.random()
                if k < 0.35:
                    t.append(f"  always {self.edge()} begin {self.drive('<=')} {self.drive('<=') if r.random() < 0.5 else ''} end")
                elif k < 0.75:
                    t.append(f"  always {self.edge()} begin {self.some(r.randrange(1, 3))} end")
                elif k < 0.85:
                    t.append(f"  initial forever begin {self.edge()}; #{r.randrange(1, 4)} {self.some(1, True)} end")
                else:
                    t.append(f"  initial begin #{r.randrange(10, 200)}; {self.some(2, True)} end")
            t.append(f"  initial #{cycles * 60 + 500} begin {end} end")
        t.append("endmodule")
        return "\n".join(t) + "\n"


def source(seed):
    return Bench(seed).source()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.stdout.write(source(int(sys.argv[1])))
