#!/usr/bin/env python3
"""Random designs of the constructs that once sent a design to the event queue (tools/digital_fuzz.py --kind constructs).

    tools/digital_constructs.py SEED

Each design has some of: `q <= #d` with all kinds of delays, tasks that read what they assign, `disable` of an enclosing block as break,
continue and return, `**`, `$clog2`, `{0{x}}`, registers of more than 64 bits written in pieces, memories with two write ports, `=` that
another block reads, logic written with `<=` or with a list that leaves something out, functions that read module variables, clocks that
are bits or expressions (of a ripple counter, too), a memory that two clocks write, state that nobody sees, counters and clocks made with `=`, pull-ups and wired nets, user-defined primitives, a `force` and a `$dumpvars` that are never
executed, late, or from the start. Nothing races (but for `// race`: the order of the text is ours): `--run`, the event queue alone and the program print the same, and dump the same.
"""
import random
import re
import sys


class Design:
    def __init__(self, seed):
        self.r = random.Random(seed * 104729 + 7)
        self.n = 0
        self.decl, self.body, self.outs, self.modules = [], [], [], []
        self.scalars = [("s", 64), ("cfg", 8)]     # anybody may read them
        self.regs = ["s", "cfg"]                   # variables that move with their own update alone
        self.race = False
        self.listed = False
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
        self.regs += [n] * (w >= 4)
        self.out(n, w)

    def clocks(self):   # two clocks, one memory
        r = self.r
        w, a, m = r.choice([4, 8, 32]), r.choice([1, 2, 3]), self.name("m")
        self.decl.append(f"  reg [{w - 1}:0] {m} [0:{(1 << a) - 1}]; integer i{m}; initial for (i{m} = 0; i{m} < {1 << a}; i{m} = i{m} + 1) {m}[i{m}] = i{m} * 3;")
        d = self.d()
        for c in r.choice([["posedge clk", "posedge ck2"], ["posedge ck2", "posedge clk"], ["negedge clk", "posedge ck2", "posedge ck2"]]):
            part = f"[{w // 2 - 1}:0]" if r.random() < 0.3 else ""
            self.body.append(f"  always @({c}) if ({self.leaf(1)}) {m}[{self.leaf(a)}]{part} <= {d}{self.expr(1)};")
        n = self.reg(w)
        self.body.append(f"  always @({r.choice(['posedge clk', 'posedge ck2'])}) {n} <= {m}[{self.leaf(a)}];")
        self.race = True
        self.out(n, w, False)

    def ripple(self):   # the bits of one vector, a clock each
        r = self.r
        n, w, e = self.reg(8), r.choice([3, 5, 8]), r.choice(["posedge", "negedge"])
        self.body.append(f"  always @(posedge clk or posedge rst) if (rst) {n}[0] <= 0; else {n}[0] <= ~{n}[0];")
        i = 1
        while i < w:
            k = min(r.choice([1, 1, 1, 2]), w - i)
            bits = f"[{i + k - 1}:{i}]" if k > 1 else f"[{i}]"
            self.body.append(f"  always @({e} {n}[{i - 1}] or posedge rst) if (rst) {n}{bits} <= 0; else {n}{bits} <= {n}{bits} + 1;")
            i += k
        if w < 8:
            self.body.append(f"  always @(posedge clk) {n}[7:{w}] <= {self.expr(1)};")
        c = self.reg(8, "c")
        self.body.append(r.choice([f"  always @* {c} = {n} ^ {{{n}[0], {n}[7:1]}};", f"  always @({n}) {c} = {n} + 1;", f"  always @* {c} = {n}[cfg[2:0]] ? {n} : {n}[2:1];"]))
        self.out(n, 8, False), self.out(c, 8, False)

    def blocking(self):   # `=` in a clocked block: read at the other edge, or a clock made of it
        r = self.r
        n, c, a, b = self.reg(8), self.reg(1), self.reg(8), self.reg(8)
        self.decl.append(f"  initial {c} = 0;")
        arst = r.choice(["", " or posedge rst"])
        self.body.append(f"  always @(posedge clk) if (rst) begin {n} = 0; {c} = 0; end else begin {n} = {n} + {r.choice([1, 3])}; if ({n}[1:0] {r.choice(['== 0', '!= 2'])}) {c} = ~{c}; end")
        self.body.append(f"  always @(negedge clk) if (rst) {a} <= 0; else {a} <= {a} + {r.choice([n, n + ' ^ ' + self.reg_leaf(4), c])};")
        self.body.append(f"  always @({r.choice(['posedge', 'negedge'])} {c}{arst}) if (rst) {b} <= 0; else {b} <= {b} + {r.choice(['5', n, a, 'cfg', self.reg_leaf(4)])};")
        self.out(a, 8, False), self.out(b, 8, False)

    def gated(self):   # what a clock made with `=` wakes comes before what one divided with `<=` does, at one edge
        r = self.r
        e, d, c, p = self.reg(1), self.reg(1), self.reg(8), self.reg(8)
        g = self.name("g")
        self.decl.append(f"  wire {g} = {e}{r.choice(['', ' | cfg[7]'])}; initial begin {e} = 0; {d} = 0; end")
        self.body.append(f"  always @(posedge clk) if ({r.choice(['1', 'rst', c + '[1]', self.reg_leaf(1)])}{r.choice([' | cfg[0]', ' | rst'])}) {e} = ~{e};")
        self.body.append(f"  always @(posedge clk) {d} <= ~{d};")
        self.body.append(f"  always @(posedge {g}) if (rst) {c} <= 0; else {c} <= {c} + 1;")
        self.body.append(f"  always @({r.choice(['negedge', 'posedge'])} {d}) if (rst) {p} <= 0; else {p} <= {{{p}[6:0], {p}[7]}} ^ {r.choice([c, c, self.reg_leaf(4)])};")
        self.out(c, 8, False), self.out(p, 8, False)

    def dead(self):   # what nobody sees
        r = self.r
        a, b, c = self.reg(16), self.reg(32), self.reg(8)
        self.body.append(f"  always @(posedge clk) begin {a} <= {{{a}[14:0], {b}[3]}} ^ {self.expr(1)}; {b} <= {a} + {b}; {c} <= {{{b}[3:0], {self.leaf(4)}}}; end")
        self.outs.append(r.choice([f"{c}[3:0]", f"{c} & 8'h0f", f"({c}[7] === 1'bx)", f"{c}[1]"]))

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

    def reg_leaf(self, w):
        """Bits of variables that change with one update each."""
        r = self.r
        n = r.choice(self.regs)
        nw = dict(self.scalars)[n]
        lo = r.randrange(nw - min(w, nw) + 1)
        return f"{n}[{lo + min(w, nw) - 1}:{lo}]"

    def ports(self):
        r = self.r
        w, a, m, d = r.choice([4, 8, 32, 40]), r.choice([1, 2, 3, 4]), self.name("m"), self.d()
        self.decl.append(f"  reg [{w - 1}:0] {m} [0:{(1 << a) - 1}]; integer i{m}; initial for (i{m} = 0; i{m} < {1 << a}; i{m} = i{m} + 1) {m}[i{m}] = i{m} * 3;")
        for _ in range(r.choice([2, 2, 3])):
            part = f"[{r.randrange(w // 2, w)}:{r.randrange(w // 2)}]" if r.random() < 0.3 else ""
            self.body.append(f"  always @({r.choice(['posedge clk'] * 5 + ['negedge clk'])}) if ({self.leaf(1)}) {m}[{self.leaf(a)}]{part} <= {d}{self.expr(1)};")
        n = self.reg(w)
        self.body.append(f"  always @(posedge clk) {n} <= {self.d()}{m}[{self.leaf(a)}];" if r.random() < 0.6 else f"  always @* {n} = {m}[{self.leaf(a)}];")
        self.out(n, w)

    def shared(self):
        r = self.r
        w, d = r.choice([4, 8, 16]), self.d()
        a, b, c = self.reg(w), self.reg(w), self.reg(w)
        blocks = [f"  always @(posedge clk) if (rst) {a} = 1; else {a} = {a} + {self.reg_leaf(4)};", f"  always @(posedge clk) {b} <= {d}{a} ^ {b if r.random() < 0.3 else self.reg_leaf(4)};",
                  f"  always @(posedge clk) if (rst) {c} <= {d}0; else if ({a}[0]) {c} <= {d}{c} + {a};"]
        if r.random() < 0.3:
            t = self.name("t")
            self.decl.append(f"  wire [{w - 1}:0] {t} = {a} + 3;")
            blocks[2] = blocks[2].replace(f"+ {a};", f"+ {t};")
        r.shuffle(blocks)
        self.body += blocks
        self.race = True
        self.out(b, w), self.out(c, w)

    def late(self):
        r = self.r
        w = r.choice([1, 8, 16])
        n = self.reg(w, "c")
        self.body.append(r.choice([f"  always @* {n} <= {self.expr()};", f"  always @* begin {n} <= {self.expr()}; if ({self.leaf(1)}) {n} <= {self.leaf(4)}; end",
                                   f"  always @* case ({self.leaf(2)}) 0: {n} <= {self.expr(1)}; 1: {n} <= {self.leaf(4)}; default: {n} <= 5; endcase"]))
        self.out(n, w)

    def lists(self):
        r = self.r
        self.listed = True
        n = self.reg(8, "c")
        a, b = r.choice(self.regs), r.choice(self.regs)
        if r.random() < 0.5:
            self.body.append(f"  always @({a}) {n} = {a} {r.choice('+^&')} {b};")
        else:
            g = self.name("fn")
            self.decl.append(f"  function [7:0] {g}(input [7:0] x); {g} = x {r.choice('+^&')} {b}; endfunction")
            if r.random() < 0.5:
                self.decl[-2] = f"  wire [7:0] {n};"
                self.body.append(f"  assign {n} = {g}({a});")
            else:
                self.body.append(f"  always @({a}) {n} = {g}({a}) + 1;")
        self.out(n, 8, False)

    def bit_clock(self):
        r = self.r
        n, a = self.reg(8), r.choice(self.regs)
        i = r.randrange(4)
        e = r.choice([f"posedge {a}[{i}]", f"negedge {a}[{i}]", f"posedge (clk & {a}[{i}])", f"posedge ({a}[{i}] ^ {a}[{i + 1 if a != 'cfg' or i < 7 else 0}])", f"negedge clk or negedge {a}[{i}]"] if a in ("s", "cfg") else [f"posedge {a}[{i}]", f"negedge {a}[{i}]"])
        self.body.append(f"  always @({e} or posedge rst) if (rst) {n} <= {self.d()}0; else {n} <= {self.d()}{n} * 3 + {self.reg_leaf(4)};" if "clk or" not in e else f"  always @({e}) if (rst) {n} <= 0; else {n} <= {n} * 3 + 1;")
        self.out(n, 8, False)

    def pulls(self):
        r = self.r
        w = r.choice([1, 1, 4])
        n, kind = self.name("b"), r.choice(["wire", "wire", "tri1", "tri0", "wand", "wor", "tri"])
        self.decl.append(f"  {kind} [{w - 1}:0] {n};")
        if kind in ("wire", "tri"):
            up = r.random() < 0.7
            for i in range(w):
                self.body.append(f"  {'pullup' if up else 'pulldown'} ({n}[{i}]);" if r.random() < 0.7 or w > 1 else f"  assign (weak0, weak1) {n} = 1'b{int(up)};")
        for _ in range(r.randrange(1, 4)):
            z = "{%d{1'bz}}" % w
            k = r.random()
            if k < 0.3 and w == 1:
                self.body.append(f"  {r.choice(['bufif1', 'bufif0', 'notif1'])} ({n}, {self.leaf(1)}, {self.leaf(1)});")
            elif k < 0.8 or kind not in ("wand", "wor"):
                self.body.append(f"  assign {n} = {self.leaf(1)} ? {self.leaf(w) if r.random() < 0.5 else '{%d{1%sb%d}}' % (w, chr(39), r.randrange(2))} : {z};")
            else:
                self.body.append(f"  assign {n} = {self.leaf(w)};")
        self.out(n, w)

    CELLS = {
        "dff": (2, "reg", "0 r : ? : 0; 1 r : ? : 1; ? f : ? : -; * ? : ? : -; ? (x1) : ? : -; ? (0x) : ? : -;"),
        "dffr": (3, "reg", "0 r 1 : ? : 0; 1 r 1 : ? : 1; ? f 1 : ? : -; ? ? 0 : ? : 0; * b 1 : ? : -; ? b p : ? : -; ? (x1) 1 : ? : -; ? (0x) 1 : ? : -;"),
        "lat": (2, "reg", "0 1 : ? : 0; 1 1 : ? : 1; ? 0 : ? : -; 0 x : 0 : 0; 1 x : 1 : 1;"),
        "jk": (3, "reg", "(01) 0 0 : ? : -; (01) 0 1 : ? : 0; (01) 1 0 : ? : 1; (01) 1 1 : 0 : 1; (01) 1 1 : 1 : 0; (?0) ? ? : ? : -; ? * ? : ? : -; ? ? * : ? : -;"),
        "mux": (3, "", "0 ? 0 : 0; 1 ? 0 : 1; ? 0 1 : 0; ? 1 1 : 1; 0 0 x : 0; 1 1 x : 1;"),
        "maj": (3, "", "0 0 ? : 0; 0 ? 0 : 0; ? 0 0 : 0; 1 1 ? : 1; 1 ? 1 : 1; ? 1 1 : 1;"),
    }

    def cell(self):
        r = self.r
        self.listed = True   # (data and clock of one may come from cfg and s, too)
        c = r.choice(list(self.CELLS) + ["comb", "seq"])
        name = f"udp_{c}"
        if c == "comb":
            k, kind = r.choice([1, 2, 3, 4]), ""
            name = self.name("udp_c")
            rows = " ".join(" ".join(format(i, f"0{k}b")) + f" : {r.choice('01')};" for i in range(1 << k) if r.random() < 0.9) or "0 " * k + ": 0;"
            rows += "".join(f" {' '.join('x' if j == k0 else b for j, b in enumerate(format(r.randrange(1 << k), f'0{k}b')))} : {r.choice('01')};" for k0 in range(k) if r.random() < 0.4)
        elif c == "seq":
            k, kind, name = 2, "reg", self.name("udp_s")
            rows = " ".join(f"{e} {o} : {q} : {r.choice('01--')};" if i == 0 else f"{o} {e} : {q} : {r.choice('01--')};" for i in range(2) for e in ("(01)", "(10)") for o in "01" for q in "01" if r.random() < 0.95)
        else:
            k, kind, rows = self.CELLS[c]
        text = f"primitive {name}(o, {', '.join('abcd'[:k])}); output o; {'reg o; ' if kind else ''}input {', '.join('abcd'[:k])}; table {rows} endtable endprimitive"
        if text not in self.modules:
            self.modules.append(text)
        for _ in range(r.choice([1, 1, 3])):
            n = self.name("u")
            self.decl.append(f"  wire {n};")
            ins = [self.leaf(1) for _ in range(k)]
            if kind:   # the clock (or gate) never moves together with the data: the order of the two is anybody's
                ins = [f"s[{r.randrange(64)}]" for _ in range(k)]
                ins[c in ("lat", "dff", "dffr")] = f"cfg[{r.randrange(8)}]"
            if c in ("dff", "dffr") and r.random() < 0.7:
                ins = [self.reg_leaf(1), "clk"] + ins[2:]
            if c == "dffr" and r.random() < 0.5:
                self.decl[-1] += f" wire n{n} = ~rst;"
                ins[2] = f"n{n}"
            if c == "jk" and r.random() < 0.7:
                ins = ["clk"] + [self.reg_leaf(1) for _ in ins[1:]]
            self.body.append(f"  {name} i{n}({n}, {', '.join(ins)});")
            self.out(n, 1, False)

    def source(self):
        r = self.r
        kinds = [self.plain, self.logic, self.tasks, self.leaves, self.powers, self.zeros, self.pieces, self.ports, self.shared, self.late, self.lists, self.bit_clock, self.pulls, self.cell, self.clocks, self.ripple, self.dead, self.blocking, self.gated]
        picks = [r.choice(kinds) for _ in range(r.randrange(2, 8))]
        if self.lists in picks:   # what a list leaves out never changes with what it names: no update lands on an edge of another clock
            self.delay = self.delay and "#2 "
            self.d = lambda: self.delay
            picks = [p for p in picks if p != self.shared]
        self.plain()
        for p in picks:
            p()
        self.logic()
        t = self.modules + ["module dut(input clk, input rst, input ck2, input [63:0] s, input [7:0] cfg, output [31:0] q);"] + self.decl + self.body + ["  assign q = " + " ^ ".join(f"({x})" for x in self.outs) + ";", "endmodule"]
        dump = r.choice(["", "", 'if ($test$plusargs("vcd")) begin $dumpfile("d.vcd"); $dumpvars; end ', 'if ($test$plusargs("vcd")) begin $dumpfile("d.vcd"); $dumpvars; end ', '$dumpfile("d.vcd"); $dumpvars; ', "late"])
        t += ["module top;", "  reg clk, rst; reg [63:0] s; reg [7:0] cfg; reg [31:0] sum; wire [31:0] q; integer i;", "  reg ck2; dut u(clk, rst, ck2, s, cfg, q);", "  initial begin ck2 = 0; #%d; forever #%d ck2 = ~ck2; end" % (r.choice([0, 1, 5]), r.choice([5, 5, 7, 3]))]
        t.append("  always @(posedge clk) if (rst) s <= 64'h%x; else s <= {s[62:0], s[63] ^ s[62] ^ s[60] ^ s[59]};" % (r.getrandbits(64) | 1))
        t += ["  initial begin", f"    {dump if dump != 'late' else ''}clk = 0; rst = 1; cfg = 3; sum = 0;", "    repeat (3) begin #5 clk = 1; #5 clk = 0; end", "    #1 rst = 0; #1 $display(\"%0t %h\", $time, q);"]
        held, follows = {}, False
        for _ in range(r.randrange(2, 6)):
            k = r.random()
            if k < 0.25 and self.held:
                n, w, net = r.choice(self.held)
                bit = f"[{r.randrange(w)}]" if net and w > 1 and r.random() < 0.4 else ""
                what = r.choice(["0", "1", "~0", "1'bx"] + ["cfg", "s[7:0]"] * (not self.listed))   # (@(cfg) and a `force` of cfg would both look at once)
                t.append(f"    force u.{n}{bit} = {what}; #{r.choice([1, 2, 7])} $display(\"f %0t %h %h\", $time, q, u.{n});")
                held[n + bit] = 1
                # Its value follows that variable, an edge of which wakes a block that may read what is forced: who comes first is open (11.4.2).
                follows = follows or what in ("cfg", "s[7:0]") and any(re.search(r"edge \(*(clk & )?%s\[" % what.split("[")[0], b) for b in self.body)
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
        t += ["    $finish;", "  end", "endmodule"] + ["// race: a block reads what another one writes with `=`"] * self.race + ["// race: a `force` follows a variable whose edge wakes a block"] * follows
        return "\n".join(t) + "\n"


def source(seed):
    return Design(seed).source()


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
