#!/usr/bin/env python3
"""Random designs of the constructs that once sent a design to the event queue (tools/digital_fuzz.py --kind constructs).

    tools/digital_constructs.py SEED

Each design has some of: `q <= #d` with all kinds of delays, tasks that read what they assign, `disable` of an enclosing block as break,
continue and return, `**`, `$clog2`, `{0{x}}`, registers of more than 64 bits written in pieces, a `force` and a `$dumpvars` that are never
executed, late, or from the start. Nothing races: `--run`, the event queue alone and the program print the same, and dump the same.
"""
import random
import sys


class Design:
    def __init__(self, seed):
        self.r = random.Random(seed * 104729 + 7)
        self.n = 0
        self.decl, self.body, self.outs, self.modules = [], [], [], []
        self.scalars = [("s", 64), ("cfg", 8)]     # anybody may read them
        self.held = []                             # what a force may name: (name, width, net)
        self.delay = self.r.choice(["", "", "#1 ", "#1 ", "#2 ", "#4 ", "#5 ", "#6 ", "#9 ", "#10 ", "#13 "])

    def name(self, k):
        self.n += 1
        return f"{k}{self.n}"

    def d(self):   # the delay of a block: that of the design, mostly
        r = self.r
        return self.delay if r.random() < 0.85 else r.choice(["", "#1 ", "#3 ", "#0 ", "#12 "])

    def leaf(self, w=None):
        r = self.r
        n, nw = r.choice(self.scalars)
        if w and w < nw:
            lo = r.randrange(nw - w + 1)
            return f"{n}[{lo + w - 1}:{lo}]" if w > 1 else f"{n}[{lo}]"
        return n

    def expr(self, depth=2):
        r = self.r
        if depth == 0 or r.random() < 0.2:
            return self.leaf(r.choice([None, 1, 4, 8, 16])) if r.random() < 0.85 else f"{r.choice([4, 8, 16])}'d{r.randrange(16)}"
        a, b = self.expr(depth - 1), self.expr(depth - 1)
        k = r.random()
        if k < 0.6:
            return f"({a} {r.choice(['+', '-', '^', '&', '|', '^'])} {b})"
        if k < 0.75:
            return f"({self.leaf(1)} ? {a} : {b})"
        if k < 0.9:
            return f"({a} {r.choice(['==', '<', '!=', '>='])} {b})"
        return f"{{{a}, {b}}}"

    def reg(self, w, kind="r"):
        n = self.name(kind)
        self.decl.append(f"  reg [{w - 1}:0] {n};")
        return n

    def out(self, n, w, state=True):
        self.outs.append(n if w <= 32 else " ^ ".join(f"{n}[{min(w, i + 32) - 1}:{i}]" for i in range(0, w, 32)))
        if state:
            self.scalars.append((n, w))

    def edge(self):
        return self.r.choice(["posedge clk"] * 4 + ["posedge clk or posedge rst", "negedge clk"])

    # ---- the constructs ----
    def plain(self):
        w = self.r.choice([1, 4, 8, 16, 32, 40])
        n, d = self.reg(w), self.d()
        self.body.append(f"  always @({self.edge()}) if (rst) {n} <= {d}{self.r.randrange(1 << min(w, 16))}; else {n} <= {d}{self.expr()};")
        self.held.append((n, w, False))
        self.out(n, w)

    def logic(self):
        r = self.r
        w = r.choice([1, 8, 16])
        if r.random() < 0.5:
            n = self.name("w")
            self.decl.append(f"  wire [{w - 1}:0] {n};")
            if w > 1 and r.random() < 0.3:
                self.body.append(f"  assign {{{n}[{w - 1}:1], {n}[0]}} = {self.expr()};")
            else:
                self.body.append(f"  assign {n} = {self.expr()};")
            self.held.append((n, w, True))
        else:
            n = self.reg(w, "c")
            self.body.append(f"  always @* begin {n} = {self.expr()}; if ({self.leaf(1)}) {n} = {n} + {self.leaf(4)}; end")
            self.held.append((n, w, False))
        self.out(n, w)

    def tasks(self):
        r = self.r
        w = r.choice([8, 16, 32])
        n, t, d = self.reg(w), self.name("tk"), self.d()
        extra = r.choice(["", f" if (a[1]) {n}[0] <= {d}a[2];", f" b = b ^ {n}[3:0]; {n}[7:4] <= {d}b;"])
        self.decl.append(f"  task {t}(input [7:0] a); reg [3:0] b; begin b = a[3:0] + 1; {n} <= {d}{n} + a;{extra} end endtask")
        done = f"if ({self.leaf(1)}) disable {t}; " if r.random() < 0.4 else ""
        t2 = self.name("tk")
        self.decl.append(f"  task {t2}; begin {done.replace(t, t2)}{n} <= {d}{{{n}[{w - 2}:0], {n}[{w - 1}]}}; end endtask")
        self.body.append(f"  always @(posedge clk) if (rst) {n} <= {d}1; else if ({self.leaf(1)}) {t}({self.leaf(8)}); else {t2};")
        self.out(n, w)

    def leaves(self):
        r = self.r
        w, n, b, c = 8, self.reg(8), self.name("blk"), self.name("one")
        self.decl.append(f"  integer i{b};")
        i, v, d = f"i{b}", self.leaf(16), self.d()
        clocked = r.random() < 0.6
        a = f"<= {d}" if clocked else "="
        kind = r.randrange(5)
        test = f"({v} >> {i}) & 1"
        loop = f"for ({i} = 0; {i} < {r.choice([4, 8, 16])}; {i} = {i} + 1)"
        if kind == 0:
            text = f"begin : {b} {n} {a} 0; {loop} if ({test}) begin {n} {a} {i} + 1; disable {b}; end end"
        elif kind == 1:
            text = f"begin {n} {a} 3; {loop} begin : {b} if ({test}) disable {b}; {n}[{i} % 8] {a} {self.leaf(1)}; end end"
        elif kind == 2:
            text = f"begin : {b} {n} {a} {self.leaf(8)}; {loop} begin : {c} if ({test}) disable {c}; if ({i} == {r.randrange(9)}) disable {b}; {n}[{i} % 8] {a} {i}; end {n}[7] {a} 1; end"
        elif kind == 3:
            text = f"begin : {b} {n} {a} 5; {i} = 0; if ({self.leaf(1)}) disable {b}; {n} {a} {self.expr()}; end"
        else:
            text = f"begin : {b} {n} {a} 1; {i} = 0; while ({i} < 20) begin {i} = {i} + 1; if ({test}) disable {b}; {n} {a} {i}; end end"
        if clocked:
            self.body.append(f"  always @(posedge clk) if (rst) {n} <= {d}0; else {text}")
        else:
            self.body.append(f"  always @* {text}")
        self.out(n, w)

    def powers(self):
        r = self.r
        w = r.choice([4, 8, 16, 32, 40, 64, 72])
        k = r.randrange(6)
        s = r.choice(["", "signed "])
        x, y = self.name("x"), self.name("y")
        wx, wy = w, r.choice([1, 2, 3, 5, 8, 32])
        self.decl.append(f"  wire {s}[{wx - 1}:0] {x} = {self.leaf(8)}{r.choice(['', ' - 4', ' & 3'])}; wire {r.choice(['', 'signed '])}[{wy - 1}:0] {y} = {self.leaf(4)}{r.choice(['', ' - 3', ' + 9'])};")
        p = [f"2 ** {y}", f"{x} ** {r.randrange(0, 6)}", f"{x} ** {y}", f"$clog2({x})", f"$clog2({x} + {self.leaf(8)}) + $clog2({y})", f"{w}'d3 ** {y}"][k]
        n = self.reg(w)
        if r.random() < 0.5:
            self.body.append(f"  always @(posedge clk) if (rst) {n} <= 1; else {n} <= {self.d()}{p};")
        else:
            self.body.append(f"  always @* {n} = {p};")
        self.out(n, w)

    def zeros(self):
        r = self.r
        m, w = self.name("zr"), r.choice([4, 8])
        self.modules.append(f"module {m} #(parameter W = 8, X = 0) (input clk, input [7:0] a, output reg [15:0] y);\n  always @(posedge clk) y <= {r.choice(['{{X{1' + chr(39) + 'b0}}, a}', '{{(W-8){a[7]}}, a}', '{a, {X{a}}, {X{1' + chr(39) + 'b1}}}', '{{X{a[1:0]}}, {X{a[3]}}, a[3:0]} + {a[1:0], {X{a}}}'])};\nendmodule")
        n = self.name("z")
        self.decl.append(f"  wire [15:0] {n};")
        self.body.append(f"  {m} #(.W({r.choice([8, 8, 10])}), .X({r.choice([0, 0, 1])})) u{n}(clk, 8'd0 | {self.leaf(8)}, {n});")
        self.out(n, 16)

    def pieces(self):
        r = self.r
        w = r.choice([65, 96, 100, 128, 192, 300])
        n, d = self.reg(w, "p"), self.d()
        cuts = sorted({0, w} | {r.choice([r.randrange(1, w), 32 * r.randrange(1, (w + 31) // 32)]) for _ in range(r.randrange(1, 6))})
        spans = list(zip(cuts, cuts[1:]))
        if r.random() < 0.5:
            m = self.name("pc")
            self.modules.append(f"module {m} #(parameter W = 8) (input clk, input rst, input [W-1:0] d, output reg [W-1:0] q);\n  always @(posedge clk) if (rst) q <= {{W{{1'b1}}}}; else q <= {d}d;\nendmodule")
            self.decl[-1] = f"  wire [{w - 1}:0] {n};"
        for lo, hi in spans:
            size = hi - lo
            src = f"{{{n}[{(lo + w - 1) % w}], {n}[{hi - 1}:{lo}]}} >> 1" if r.random() < 0.4 else f"{n}[{(lo * 7) % (w - size + 1) + size - 1}:{(lo * 7) % (w - size + 1)}] ^ {self.leaf(8)}"
            if self.decl[-1].startswith("  wire"):
                self.body.append(f"  wire [{size - 1}:0] d{n}_{lo} = {src}; {m} #({size}) u{n}_{lo}(clk, rst, d{n}_{lo}, {n}[{hi - 1}:{lo}]);")
            else:
                self.body.append(f"  always @(posedge clk) if (rst) {n}[{hi - 1}:{lo}] <= {r.randrange(1 << min(size, 16))}; else {n}[{hi - 1}:{lo}] <= {d}{src};")
        self.out(n, w)

    def source(self):
        r = self.r
        kinds = [self.plain, self.logic, self.tasks, self.leaves, self.powers, self.zeros, self.pieces]
        self.plain()
        for _ in range(r.randrange(2, 7)):
            r.choice(kinds)()
        self.logic()
        t = self.modules + ["module dut(input clk, input rst, input [63:0] s, input [7:0] cfg, output [31:0] q);"] + self.decl + self.body + ["  assign q = " + " ^ ".join(f"({x})" for x in self.outs) + ";", "endmodule"]
        dump = r.choice(["", "", 'if ($test$plusargs("vcd")) begin $dumpfile("d.vcd"); $dumpvars; end ', 'if ($test$plusargs("vcd")) begin $dumpfile("d.vcd"); $dumpvars; end ', '$dumpfile("d.vcd"); $dumpvars; ', "late"])
        t += ["module top;", "  reg clk, rst; reg [63:0] s; reg [7:0] cfg; reg [31:0] sum; wire [31:0] q; integer i;", "  dut u(clk, rst, s, cfg, q);"]
        t.append("  always @(posedge clk) if (rst) s <= 64'h%x; else s <= {s[62:0], s[63] ^ s[62] ^ s[60] ^ s[59]};" % (r.getrandbits(64) | 1))
        t += ["  initial begin", f"    {dump if dump != 'late' else ''}clk = 0; rst = 1; cfg = 3; sum = 0;", "    repeat (3) begin #5 clk = 1; #5 clk = 0; end", "    #1 rst = 0; #1 $display(\"%0t %h\", $time, q);"]
        held = {}
        for _ in range(r.randrange(2, 6)):
            k = r.random()
            if k < 0.25 and self.held:
                n, w, net = r.choice(self.held)
                bit = f"[{r.randrange(w)}]" if net and w > 1 and r.random() < 0.4 else ""
                what = r.choice(["0", "1", "cfg", "~0", "s[7:0]", "1'bx"])
                t.append(f"    force u.{n}{bit} = {what}; #{r.choice([1, 2, 7])} $display(\"f %0t %h %h\", $time, q, u.{n});")
                held[n + bit] = 1
            elif k < 0.5 and held:
                n = r.choice(sorted(held))
                del held[n]
                t.append(f"    release u.{n}; $display(\"r %0t %h %h\", $time, q, u.{n}); #{r.choice([1, 2, 6])} $display(\"r %0t %h\", $time, q);")
            elif k < 0.6 and self.held:
                t.append(f"    if ($test$plusargs(\"bad\")) force u.{r.choice(self.held)[0]} = 0;")
            elif k < 0.7 and dump == "late":
                dump = ""
                t.append(r.choice(['    $dumpfile("d.vcd"); $dumpvars;', '    $dumpfile("d.vcd"); $dumpvars(0, u); #3 $dumpoff;']))
                if "off" in t[-1] and r.random() < 0.5:
                    t.append("    repeat (4) begin #5 clk = 1; #5 clk = 0; end #1 $dumpon; #2;")
            elif k < 0.8:
                t.append(f"    #1 cfg = {r.randrange(256)}; #1 $display(\"c %0t %h\", $time, q);")
            look = r.choice(["", "", "sum = {sum[30:0], sum[31]} ^ q;", "if (i % 9 == 4) $display(\"%0t %h\", $time, q);"])
            half = r.choice([5, 5, 5, 3, 8])
            a, b = r.choice([(f"#{half}", f"#{half}")] * 5 + [(f"#{half - 1} cfg = cfg + 1; #1", f"#{half}"), (f"#{half}", f"#1 cfg = s[7:0]; #{half - 1}"), (f"#{half}", f"#1 sum = sum ^ q; #1 sum = sum + q; #{half - 2 or 1}")])
            t.append(f"    for (i = 0; i < {r.choice([2, 9, 30, 80])}; i = i + 1) begin {a} clk = 1; {b} clk = 0; {look} end")
            t.append(f"    #{r.choice([1, 1, 4, 20])} $display(\"%0t %h %h\", $time, q, sum);")
        t += ["    $finish;", "  end", "endmodule"]
        return "\n".join(t) + "\n"


def source(seed):
    return Design(seed).source()


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
