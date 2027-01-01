#!/usr/bin/env python3
"""Random netlists that keep the event queue busy, for tools/digital_fuzz.py --kind events.

    tools/digital_events.py SEED

Nets of every width and arrays of nets, driven bit by bit, in parts, by several drivers that let go, with strengths and
with net types that add something; assignments, gates and primitives with constant and varying delays, short pulses
among them; instances whose ports are single bits of a bus; forces on parts of nets while their drivers move. Processes
that wait for bits of nets print in the order in which they are woken, so the transcript shows the order within a time
step: src/dig/elements.cpp promises to keep the one that an event per evaluation gives. A bench writes several bits, one
after the other, without time between.
"""
import random
import sys

UDPS = """primitive p_dff(q, d, c); output q; reg q; input d, c;
  table 0 r : ? : 0; 1 r : ? : 1; ? f : ? : -; * ? : ? : -; endtable
endprimitive
primitive p_latch(q, d, g); output q; reg q; input d, g; initial q = 1'b0;
  table 0 1 : ? : 0; 1 1 : ? : 1; ? 0 : ? : -; ? x : ? : -; endtable
endprimitive
primitive p_mux(y, a, b, s); output y; input a, b, s;
  table 0 ? 0 : 0; 1 ? 0 : 1; ? 0 1 : 0; ? 1 1 : 1; 0 0 x : 0; 1 1 x : 1; endtable
endprimitive
module inv #(parameter D = 1)(input a, output y); assign #D y = ~a; endmodule
module thru #(parameter W = 1)(input [W-1:0] a, output [W-1:0] y);
  wire [W-1:0] m; assign m = a; assign y = m;
endmodule
"""
WIDTHS = [1, 1, 1, 2, 4, 7, 8, 16, 32, 33, 63, 64, 65, 80, 128, 200]
GATES = ["and", "or", "xor", "nand", "nor", "xnor", "not", "buf", "bufif1", "notif0", "nmos", "p_dff", "p_latch",
         "p_mux", "inv", "inv", "assign", "assign", "pullup"]
INPUTS = {"not": 1, "buf": 1, "bufif1": 2, "notif0": 2, "nmos": 2, "p_dff": 2, "p_latch": 2, "p_mux": 3}


class Netlist:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.decls, self.body, self.n = [], [], 0
        self.sources = []   # what may be read: (name, width, elements; 0: no array)

    def one(self, *a):
        return self.r.choice(a)

    def delay(self, count=3):
        r = self.r
        if r.random() < .35:
            return ""
        if r.random() < .04:
            return "#(dly) "
        return f"#({', '.join(str(r.randrange(7)) for _ in range(r.randrange(1, count + 1)))}) "

    # ---- reading ----
    def bit(self):
        name, w, n = self.r.choice(self.sources)
        return name + (f"[{self.r.randrange(n)}]" if n else "") + (f"[{self.r.randrange(w)}]" if w > 1 else "")

    def leaf(self, w):
        r = self.r
        if r.random() < .08:
            return f"{w}'b" + "".join(r.choice("01xz") for _ in range(w)) if w <= 64 else f"{{{w}{{1'b1}}}}"
        name, have, n = r.choice(self.sources)
        if n:
            name += "[" + (f"ix % {n}" if r.random() < .15 else str(r.randrange(n))) + "]"
        if have == 1 or r.random() < .5:
            return name
        k = r.randrange(1, min(have, w) + 1)
        lo = r.randrange(have - k + 1)
        if r.random() < .12:
            return f"{name}[ix +: {k}]"
        return f"{name}[{lo + k - 1}:{lo}]" if k > 1 else f"{name}[{lo}]"

    def expr(self, w, depth):
        r = self.r
        if depth == 0 or r.random() < .2:
            return self.leaf(w)
        x = lambda: self.expr(w, depth - 1)
        y = lambda: self.expr(self.one(1, 3, 8, w), depth - 1)
        return r.choice([
            lambda: f"({x()} {self.one('&', '|', '^', '~^', '+', '-', '*')} {x()})",
            lambda: f"({x()} {self.one('&', '|', '^')} {x()})",
            lambda: f"(~{x()})",
            lambda: f"({y()} ? {x()} : {x()})",
            lambda: f"({y()} {self.one('==', '!=', '===', '!==', '<', '<=', '>', '>=', '&&', '||')} {y()})",
            lambda: f"({self.one('&', '|', '^', '~&', '~|', '~^', '!', '-')}{y()})",
            lambda: f"({x()} {self.one('<<', '>>', '>>>', '<<<')} {self.one('ix', '1', '3', '70')})",
            lambda: "{" + ", ".join(self.leaf(w) for _ in range(r.randrange(1, 4))) + "}",
            lambda: f"{{{r.randrange(1, 4)}{{{self.bit()}}}}}",
            lambda: f"($signed({x()}) {self.one('+', '>>>', '<', '>=', '*')} $signed({x()}))"])()

    # ---- nets ----
    def net(self):
        r = self.r
        self.n += 1
        name, w = f"n{self.n}", r.choice(WIDTHS)
        elements = r.choice([0, 0, 0, 0, 3, 9, 40])
        kind = r.choice(["wire"] * 12 + ["tri", "wand", "wor", "tri0", "tri1", "trireg"])
        own = f"#{r.randrange(1, 5)} " if r.random() < .06 else ""
        size = f"[{w - 1}:0] " if w > 1 else ""
        self.decls.append(f"{kind} {size}{own}{name}{f' [0:{elements - 1}]' if elements else ''};")
        for e in range(elements or 1):
            target = f"{name}[{e}]" if elements else name
            for _ in range(1 if elements > 8 else r.choice([1, 1, 1, 1, 2, 3])):
                self.drive(target, w, 1 if elements > 8 else 2)
        self.sources.append((name, w, elements))

    def strength(self):
        if self.r.random() >= .08:
            return ""
        s = ("strong", "pull", "weak", "supply")
        return f"({self.one(*s)}0, {self.one(*s)}1) "

    def drive(self, net, w, depth):
        r, how = self.r, self.r.random()
        if how < .45 or w == 1 and how < .55:
            e = self.expr(w, depth)
            if r.random() < .3:
                e = f"{self.bit()} ? {e} : {w}'bz"
            self.body.append(f"assign {self.strength()}{self.delay()}{net} = {e};")
        elif how < .55:   # in two parts, or over one another
            cut, lap = r.randrange(1, w), r.choice([0, 0, 0, 1])
            self.body.append(f"assign {self.delay()}{net}[{w - 1}:{cut}] = {self.expr(w - cut, depth)};")
            self.body.append(f"assign {self.delay()}{net}[{min(cut - 1 + lap, w - 1)}:0] = {self.expr(cut, depth)};")
        elif how < .6:
            port = f"p{self.n}_{len(self.body)}"
            self.body.append(f"wire [{w - 1}:0] {port} = {self.expr(w, 1)}; thru #({w}) t{port}({port}, {net});")
        elif how < .65 and w > 1:
            cut = r.randrange(1, w)
            to = f"{{{net}[{w - 1}:{cut}], {net}[{cut - 1}:0]}}"
            self.body.append(f"assign {self.delay()}{to} = {self.expr(w, depth)};")
        else:   # bit by bit
            for i in range(w) if w <= 80 else r.sample(range(w), 40):
                self.gate(f"{net}[{i}]" if w > 1 else net)

    def gate(self, y):
        kind, b = self.r.choice(GATES), self.bit
        name = f"g{self.n}_{len(self.body)}"
        if kind == "assign":
            self.body.append(f"assign {self.delay()}{y} = {b()} {self.one('^', '&', '|')} {b()};")
        elif kind == "inv":
            self.body.append(f"inv #({self.r.randrange(5)}) {name}({b()}, {y});")
        elif kind == "pullup":
            self.body.append(f"pullup {name}({y}); buf {self.delay(2)}{name}b({y}, {b()});")
        else:
            inputs = ", ".join(b() for _ in range(INPUTS.get(kind) or self.r.randrange(2, 5)))
            strength = "" if kind == "nmos" else self.strength()
            delay = self.delay(3 if kind in ("bufif1", "notif0", "nmos") else 2)
            self.body.append(f"{kind} {strength}{delay}{name}({y}, {inputs});")

    # ---- who looks, and who writes ----
    def watchers(self):
        for k in range(self.r.randrange(3, 9)):
            event = self.one("", "", "posedge ", "negedge ") + self.bit() + self.one("", "", f" or {self.bit()}")
            self.body.append(f"always @({event}) if (shown < 400) begin shown = shown + 1; "
                             f"$display(\"%0t w{k} %b %b\", $time, {self.bit()}, {self.bit()}); end")

    def bench(self, regs):
        r, s = self.r, []
        wires = [x for x in self.sources if x[0].startswith("n") and not x[2]]
        for _ in range(r.randrange(25, 60)):
            for _ in range(r.choice([1, 1, 2, 5])):
                name, w, n = r.choice(regs)
                to = name + (f"[{r.randrange(n)}]" if n else "")
                to += f"[{r.randrange(w)}]" if w > 1 and r.random() < .5 else ""
                s.append(f"{to} = {self.one('~' + to, '{8{$random(seed)}}', '{8{$random(seed)}}', chr(39) + 'bx', '0')};")
            if wires and r.random() < .12:
                name, w, _ = r.choice(wires)
                to = name + (f"[{r.randrange(w)}]" if w > 1 and r.random() < .5 else "")
                s.append(f"force {to} = {self.one('0', '1', self.bit())};" if r.random() < .6 else f"release {to};")
            s.append(self.one("#0;", "", f"ix = {r.randrange(70)};", "#1;", "#1;", f"#{r.randrange(1, 12)};",
                              f"#{r.randrange(1, 12)};", "#20 show;", "#5000 show;"))
        return "\n    ".join(s)

    def source(self):
        r = self.r
        regs = [(f"r{i}", r.choice(WIDTHS), r.choice([0, 0, 0, 4])) for i in range(r.randrange(2, 6))]
        self.sources = list(regs)
        for _ in range(r.randrange(4, 12)):
            self.net()
        self.watchers()
        show = " ".join(f'$display("%0t {n} %b", $time, {n}{"[0]" if k else ""});' for n, _, k in self.sources)
        variables = [f"reg [{w - 1}:0] {n}{f' [0:{k - 1}]' if k else ''};" for n, w, k in regs]
        monitor = f"$monitor(\"%0t m %b %b\", $time, {self.bit()}, {self.bit()});" if r.random() < .3 else ""
        items = "\n  ".join(variables + self.decls + self.body)
        return f"""{UDPS}// race: the order within a time step is the queue's
module top;
  integer seed, shown, dly; reg [6:0] ix;
  {items}
  task show; begin {show} end endtask
  initial begin
    seed = {r.randrange(1 << 30)}; shown = 0; dly = 2; ix = 1; {monitor}
    {self.bench(regs)}
    #50 show; $finish;
  end
endmodule
"""


def source(seed):
    return Netlist(seed).source()


if __name__ == "__main__":
    print(source(int(sys.argv[1])))
