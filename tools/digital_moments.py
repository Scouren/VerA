#!/usr/bin/env python3
"""Random designs without a race, of everything ordinary Verilog mixes (tools/digital_fuzz.py --kind moments).

    tools/digital_moments.py SEED

The other generators each aim at one construct; this one puts all of them side by side and still knows that the standard leaves
one result only. For every signal it keeps the *moments* at which it may change: a phase of the period of ten ticks and a level
within that time step (0: in the active region before any `<=` has written, 1: with the first `<=` writes, 2: with those of what
they have woken). A process that wakes at a moment reads nothing that may change at the same one, so 11.4.2 has nothing to decide:
the event queue, the static schedule and the compiled program must print the same.

    phase 5, 15    edges of clock c0         phase 2     edges of clock c1 (another period)
    phase 6, 7     what `#1`, `#2` after c0 gives            phase 8     the bench writes inputs
    phase 1        the bench looks

A first value that a declaration gives races with the `always` blocks that begin at time 0 (11.4.1): half of the designs have such
(`// race`: the program against `--run` alone); in the others an `initial` gives each at a time of its own.

In it: clocks that the design makes with `=`, `<=`, gates and latches; asynchronous resets; latches, `case` without a default, event
lists that leave something out, functions that read the module's variables, logic that never runs or runs once; `<=` in logic;
`#d` before, within and after assignments; memories, vectors over 64 bits, writes of single bits; variables that the bench or an
`initial` writes from outside, `force`, `disable`, `fork`; threads that look in the middle of a time step; several unlike instances.
"""
import random
import sys

B, C0, C1, D1, D2, LOOK = "b", "c0", "c1", "d1", "d2", "look"


class Signal:
    def __init__(self, name, width, moments, net=False, depth=0, signed=False):
        self.name, self.width, self.moments, self.net, self.depth, self.signed = name, width, frozenset(moments), net, depth, signed


class Dut:
    def __init__(self, r):
        self.r, self.lines, self.decl = r, [], []
        self.count = 0
        self.pokes = []          # variables that the bench writes from outside, at phase B
        self.clocks = [Signal("c0", 1, {(C0, 0)}, True), Signal("c1", 1, {(C1, 0)}, True)]
        self.signals = [Signal("a", 8, {(B, 0)}, True), Signal("b", r.choice([1, 5, 16, 33]), {(B, 0)}, True), Signal("en", 1, {(B, 0)}, True), Signal("sel", 3, {(B, 0)}, True)]
        self.resets = [Signal("rst", 1, {(B, 0)}, True)]
        self.memories = []       # (name, width, log2 of the words, moments)
        self.prints = 0
        self.ranges = {}         # name: its bounds, where they are not [width - 1:0]
        self.declared = r.random() < .5
        self.first = r.choice([.2, .9, 1, 1])    # how many registers have a first value: an x spreads

    def new(self, kind):
        self.count += 1
        return f"{kind}{self.count}"

    # ---- expressions over what may be read ----
    def readable(self, wakes, among=None):
        return [s for s in (among or self.signals) if not (s.moments & wakes)]

    def leaf(self, sc):
        r = self.r
        if not sc or r.random() < .12:
            w = r.choice([1, 3, 8, 16])
            return f"{w}'{r.choice(['', '', 's'])}h{r.getrandbits(w):x}" if r.random() < .93 else f"4'b{''.join(r.choice('01xz') for _ in range(4))}"
        s = r.choice(sc)
        k = r.random()
        if s.width > 1 and k < .15:
            return s.name + self.span(s.name, bit := r.randrange(s.width), bit)
        if s.width > 3 and k < .25:
            lo = r.randrange(s.width - 1)
            return s.name + self.span(s.name, r.randrange(lo, s.width), lo)
        if s.width > 4 and k < .33:
            return f"{s.name}[{self.small(sc)} {r.choice(['+:', '-:'])} {r.randrange(1, 5)}]"
        return s.name

    def span(self, name, high, low):
        """Bits [high:low], counted from the lowest, as the declaration of `name` numbers them."""
        left, right = self.ranges.get(name, (1, 0))
        number = (lambda bit: right + bit) if left >= right else (lambda bit: right - bit)
        return f"[{number(high)}]" if high == low else f"[{number(high)}:{number(low)}]"

    def small(self, sc):
        few = [s for s in sc if s.width <= 5]
        return self.r.choice(few).name if few else str(self.r.randrange(8))

    def expr(self, sc, depth=2):
        r = self.r
        if depth == 0 or r.random() < .2:
            return self.leaf(sc)
        a, b = self.expr(sc, depth - 1), self.expr(sc, depth - 1)
        k = r.random()
        if k < .5:
            return f"({a} {r.choice(['+', '-', '^', '&', '|', '+', '^', '~^', '*'])} {b})"
        if k < .62:
            return f"({a} {r.choice(['==', '!=', '<', '>=', '===', '!==', '&&', '||'])} {b})"
        if k < .74:
            return f"({self.expr(sc, 0)} ? {a} : {b})"
        if k < .82:
            return f"({a} {r.choice(['<<', '>>', '>>>', '<<<'])} {self.small(sc)})"
        if k < .9:
            return f"{{{a}, {b}}}" if "'" not in a + b else f"({a} ^ {b})"
        if k < .96:
            return f"({r.choice(['~', '-', '!', '&', '|', '^', '~|'])}{a})"
        return f"({a} {r.choice(['/', '%'])} {b})"

    def cond(self, sc):
        return self.r.choice([self.leaf(sc), self.expr(sc, 1), self.expr(sc, 2)])

    def place(self, name, width, sc):
        """Where a statement writes: all of the variable mostly, a bit or a part now and then."""
        k = self.r.random()
        if width == 1 or k < .7:
            return name
        if k < .8:
            return name + self.span(name, bit := self.r.randrange(width), bit)
        if k < .9:
            return f"{name}[{self.small(sc)}]"
        lo = self.r.randrange(width)
        return name + self.span(name, self.r.randrange(lo, width), lo)

    def body(self, targets, sc, op, depth=2):
        """Statements that write some of `targets` (name, width)."""
        r, out = self.r, []
        for _ in range(r.randrange(1, 4)):
            k = r.random()
            if depth and k < .3:
                out.append(f"if ({self.cond(sc)}) begin {self.body(targets, sc, op, depth - 1)} end")
                if r.random() < .6:
                    out.append(f"else begin {self.body(targets, sc, op, depth - 1)} end")
            elif depth and k < .42:
                kind, n = r.choice(["case", "case", "casez", "casex"]), r.randrange(1, 5)
                items = " ".join(f"{r.choice(['', '2'])}{i}: begin {self.body(targets, sc, op, 0)} end" if kind == "case" else
                                 f"3'b{''.join(r.choice('01?') for _ in range(3))}: begin {self.body(targets, sc, op, 0)} end" for i in range(n))
                out.append(f"{kind} ({self.small(sc)}) {items} {'default: begin ' + self.body(targets, sc, op, 0) + ' end' if r.random() < .5 else ''} endcase")
            else:
                n, w = r.choice(targets)
                out.append(f"{self.place(n, w, sc)} {op} {self.expr(sc)};")
        return "\n      ".join(out)

    def width(self):
        return self.r.choice([1, 1, 2, 3, 5, 8, 8, 13, 16, 32, 33, 64, 65, 100])

    def begin(self, name, value):
        """The text that a declaration has behind it for a first value."""
        if self.r.random() >= self.first:
            return ""
        if self.declared:
            return f" = {value}"
        self.count += 1
        self.lines.append(f"  initial #1.{self.count:03} {name} = {value};")
        return ""

    def declare(self, kind, name, width, tail=""):
        r = self.r
        sign = "signed " if r.random() < .15 else ""
        left, right = width - 1, 0
        if width > 1 and r.random() < .15:
            first = r.choice([0, 0, 1, -3, 5])
            left, right = r.choice([(first, first + width - 1), (first + width - 1, first)])
            self.ranges[name] = left, right
        self.decl.append(f"  {kind} {sign}[{left}:{right}] {name}{tail};" if width > 1 else f"  {kind} {name}{tail};")

    # ---- processes ----
    def clocked(self):
        """`always @(edge of a clock [or a reset])`: registers, perhaps a memory, perhaps a variable of its own."""
        r = self.r
        clock = r.choice(self.clocks)
        reset = r.choice(self.resets) if r.random() < .3 and not (self.resets[0].moments & clock.moments) else None
        wakes = clock.moments | (reset.moments if reset else frozenset())
        sc = self.readable(wakes)
        regs = [(self.new("r"), self.width()) for _ in range(r.randrange(1, 4))]
        wait = r.choice([0] * 6 + [1, 2]) if clock.name == "c0" and not reset else 0
        late = {(D1 if wait == 1 else D2, 0) if wait else (p, l + 1) for p, l in wakes}
        op = f"<= #{wait}" if wait else "<="
        for n, w in regs:
            self.declare("reg", n, w, self.begin(n, r.getrandbits(8)))
        own, text = [], ""
        if r.random() < .3:      # a variable that it writes before it reads it
            v, w = self.new("v"), self.width()
            self.declare("reg", v, w)
            own = [Signal(v, w, set())]
            text = f"{v} = {self.expr(sc)};\n      "
            if r.random() < .4:
                text += f"if ({self.cond(sc)}) {self.place(v, w, sc)} = {self.expr(sc + own, 1)};\n      "
        mine = [Signal(n, w, late) for n, w in regs]
        rich = sc + own + ([] if wait else [s for s in mine if not s.moments & wakes])
        text += self.body(regs, rich, op)
        if self.memories and r.random() < .4:
            m, w, bits, moments = r.choice(self.memories)
            if not moments & wakes:
                n, wide = r.choice(regs)
                text += f"\n      {n} {op} {m}[{self.expr(sc, 1)}];"
        if r.random() < .2 and not wait:
            m, w, bits = self.new("m"), r.choice([1, 8, 20]), r.choice([1, 2, 4, 6])
            self.declare("reg", m, w, f" [0:{(1 << bits) - 1}]")
            if r.random() < self.first:
                self.count += 1
                self.lines.append(f"  integer i{m}; initial {'' if self.declared else f'#1.{self.count:03} '}for (i{m} = 0; i{m} < {1 << bits}; i{m} = i{m} + 1) {m}[i{m}] = i{m} * 5;")
            text += f"\n      if ({self.cond(sc)}) {m}[{self.expr(rich, 1)}] <= {self.expr(rich)};"
            self.memories.append((m, w, bits, late))
        if r.random() < .08:
            self.prints += 1
            text += f"\n      if ({self.cond(sc)}) {r.choice(['$display', '$strobe', '$display'])}(\"P%m %0t %h\", $time, {self.leaf(mine + sc)});"
        edge = r.choice(["posedge", "posedge", "negedge"])
        if reset:
            text = f"if ({'' if (e := r.choice(['posedge', 'negedge'])) == 'posedge' else '!'}{reset.name}) begin " + " ".join(
                f"{n} {op} {r.choice(['0', '1', '-1', '8' + chr(39) + 'h5a'])};" for n, _ in regs) + f" end else begin {text} end"
            edge += f" {clock.name} or {e} {reset.name}"
        else:
            edge += f" {clock.name}"
        self.lines.append(f"  always @({edge}) begin\n      {text}\n  end")
        for s in mine:
            if r.random() < .12 and (B, 0) not in s.moments:   # somebody writes it from outside as well
                s = Signal(s.name, s.width, s.moments | {(B, 0)})
                self.pokes.append(s)
            self.signals.append(s)

    def assign(self):
        r = self.r
        sc = r.sample(self.signals, min(len(self.signals), r.randrange(1, 5)))
        n, w = self.new("w"), self.width()
        self.declare("wire", n, w)
        moments = frozenset().union(*(s.moments for s in sc))
        delay = ""
        if r.random() < .12 and not any(p in (D1, D2, B) for p, _ in moments):
            d = r.choice([1, 2])
            delay, moments = f"#{d} ", {(D1 if d == 1 else D2, 0)} if all(p == C0 for p, _ in moments) else None
            if moments is None:
                delay, moments = "", frozenset().union(*(s.moments for s in sc))
        k = r.random()
        if k < .75 or w < 3:
            self.lines.append(f"  assign {delay}{n} = {self.expr(sc, 3)};")
        elif k < .9:
            m = r.randrange(1, w)
            self.lines.append(f"  assign {delay}{n}{self.span(n, w - 1, m)} = {self.expr(sc)};\n  assign {delay}{n}{self.span(n, m - 1, 0)} = {self.expr(sc)};")
        else:                    # two drivers that let go of it
            c = r.choice(sc)
            self.lines.append(f"  assign {n} = {c.name}[0] ? {self.expr(sc, 1)} : {w}'bz;\n  assign {n} = {c.name}[0] ? {w}'bz : {self.expr(sc, 1)};" if c.width > 1 else
                              f"  assign {n} = {c.name} ? {self.expr(sc, 1)} : {w}'bz;\n  assign {n} = {c.name} ? {w}'bz : {self.expr(sc, 1)};")
        self.signals.append(Signal(n, w, moments, True))

    def full(self):
        """`always @*` that gives its variables a value on every path."""
        r = self.r
        sc = r.sample(self.signals, min(len(self.signals), r.randrange(1, 5)))
        outs = [(self.new("y"), self.width()) for _ in range(r.randrange(1, 3))]
        for n, w in outs:
            self.declare("reg", n, w)
        first = "\n      ".join(f"{n} = {self.expr(sc, 1)};" for n, _ in outs)
        named = "*" if r.random() < .7 else " or ".join(s.name for s in sc)
        self.lines.append(f"  always @({named}) begin\n      {first}\n      {self.body(outs, sc, '=')}\n  end")
        moments = frozenset().union(*(s.moments for s in sc))
        self.signals += [Signal(n, w, moments, True) for n, w in outs]

    def latch(self):
        """What opens it changes at other moments than what goes through it."""
        r = self.r
        opens = r.choice([s for s in self.signals + self.clocks if s.width <= 3])
        through = self.readable(opens.moments)
        if not through:
            return
        sc = r.sample(through, min(len(through), 3))
        n, w = self.new("l"), self.width()
        self.declare("reg", n, w)
        e = opens.name
        if r.random() < .7:
            self.lines.append(f"  always @* if ({r.choice(['', '!'])}{e}) {self.place(n, w, sc) if r.random() < .3 else n} = {self.expr(sc)};")
        else:
            self.lines.append(f"  always @* case ({e}) 0: {n} = {self.expr(sc)}; 1: {n} = {self.expr(sc)}; endcase")
        self.signals.append(Signal(n, w, opens.moments.union(*(s.moments for s in sc)), True))

    def short(self):
        """Logic that wakes with one signal and reads others, straight or in a function: it takes what they are at that moment."""
        r = self.r
        wakes = r.choice([s for s in self.signals if s.width < 40])
        others = self.readable(wakes.moments)
        if not others:
            return
        sc = r.sample(others, min(len(others), 3)) + [wakes]
        n, w = self.new("s"), self.width()
        k = r.random()
        if k < .5:
            self.declare("reg", n, w)
            self.lines.append(f"  always @({wakes.name}) {n} = {self.expr(sc)};" if r.random() < .6 else
                              f"  always @({wakes.name}) begin {n} = {self.expr(sc)}; if ({self.cond(sc)}) {n} = {n} + 1; end")
        else:
            f = self.new("f")
            self.declare("wire", n, w)
            self.decl.append(f"  function [{w - 1}:0] {f}(input [{wakes.width - 1}:0] x); {f} = x ^ {self.expr(sc[:-1])}; endfunction")
            self.lines.append(f"  assign {n} = {f}({wakes.name});")
        self.signals.append(Signal(n, w, wakes.moments, True))

    def late(self):
        """Logic with `<=`: its values come a level later."""
        r = self.r
        sc = r.sample(self.signals, min(len(self.signals), 3))
        n, w = self.new("z"), self.width()
        self.declare("reg", n, w)
        self.lines.append(f"  always @* {n} <= {self.expr(sc)};")
        self.signals.append(Signal(n, w, {(p, l + 1) for s in sc for p, l in s.moments}))

    def clock(self):
        """A clock that the design makes."""
        r = self.r
        root = r.choice(self.clocks[:2])
        n = self.new("k")
        k = r.random()
        if k < .3:
            self.declare("reg", n, 1, self.begin(n, 0))
            op = r.choice(["=", "<="])
            start = r.choice(["", "if (rst) ", "if (rst) "])
            self.lines.append(f"  always @(posedge {root.name}) {start and start + n + ' ' + op + ' 0; else '}{n} {op} ~{n};")
            self.clocks.append(Signal(n, 1, {(p, l + (op == '<=')) for p, l in root.moments}, True))
            return
        gates = [s for s in self.readable(root.moments) if s.width == 1]
        if not gates:
            return
        g = r.choice(gates)
        self.declare("wire", n, 1)
        if k < .6:
            self.lines.append(f"  assign {n} = {root.name} {r.choice('&|')} {g.name};")
            self.clocks.append(Signal(n, 1, root.moments | g.moments, True))
        else:                    # the usual cell: a latch that is open while the clock is low, and a gate
            q = self.new("e")
            self.declare("reg", q, 1)
            self.lines.append(f"  always @* if (!{root.name}) {q} = {g.name};\n  assign {n} = {root.name} & {q};")
            self.clocks.append(Signal(n, 1, root.moments, True))

    def thread(self):
        """`always` that waits in its body, or a clocked one with a delay before or within its assignments."""
        r = self.r
        clock = self.clocks[0]
        sc = self.readable(clock.moments)
        n, w = self.new("t"), self.width()
        self.declare("reg", n, w, self.begin(n, r.getrandbits(3)))
        d = r.choice([1, 2])
        then = {(D1 if d == 1 else D2, 0)}
        safe = [s for s in sc if not s.moments & then]
        k = r.random()
        if k < .4:
            self.lines.append(f"  always @(posedge c0) begin #{d} {n} = {self.expr(safe)}; end")
        elif k < .7:
            self.lines.append(f"  always @(posedge c0) {n} = #{d} {self.expr(sc)};")
        else:
            self.lines.append(f"  always begin @(posedge c0); if ({self.cond(sc)}) begin : blk{n} #{d} {n} = {self.expr(safe)}; if ({self.cond(safe)}) disable blk{n}; {n} = ~{n}; end end")
        self.signals.append(Signal(n, w, then))

    def rare(self):
        """An `initial` that gives a variable its values, or logic that nothing ever wakes."""
        r = self.r
        n, w = self.new("i"), self.width()
        k = r.random()
        if k < .4:
            self.declare("reg", n, w)
            self.lines.append(f"  initial begin #8 {n} = {r.getrandbits(8)}; #{r.choice([40, 100, 500])} {n} = {n} + {r.randrange(9)}; end")
            self.signals.append(Signal(n, w, {(B, 0)}))
        elif k < .7:
            self.declare("reg", n, w)
            idle = self.new("idle")
            self.declare("reg", idle, 4)
            self.lines.append(f"  always @({idle}) {n} = {self.expr(self.signals[:2])};")
            self.signals.append(Signal(n, w, set(), True))
        else:
            self.declare("wire", n, w)
            self.lines.append(f"  assign {n} = {r.getrandbits(8)};")
            self.signals.append(Signal(n, w, set(), True))

    def table(self):
        """Nets in an array, some of them made of others, read with an index that varies."""
        r = self.r
        sc = r.sample(self.signals, min(len(self.signals), 3))
        n, w, size = self.new("n"), r.choice([1, 4, 9]), r.choice([2, 4, 5])
        self.decl.append(f"  wire [{w - 1}:0] {n} [0:{size - 1}];")
        for i in range(size):
            self.lines.append(f"  assign {n}[{i}] = {f'{n}[{i - 1}] ^ ' if i and r.random() < .5 else ''}{self.expr(sc, 1)};")
        out = self.new("w")
        self.declare("wire", out, w)
        self.lines.append(f"  assign {out} = {n}[{self.small(sc)}] {r.choice('+^&')} {n}[{r.randrange(size)}];")
        self.signals.append(Signal(out, w, frozenset().union(*(s.moments for s in sc)), True))

    def gates(self):
        r = self.r
        bits = [s for s in self.signals if s.width == 1]
        if len(bits) < 2:
            return
        sc = r.sample(bits, min(len(bits), 3))
        n = self.new("g")
        self.declare("wire", n, 1)
        kind = r.choice(["and", "nand", "or", "nor", "xor", "xnor", "buf", "not", "bufif1", "notif0"])
        few = {"buf": 1, "not": 1, "bufif1": 2, "notif0": 2}.get(kind, len(sc))
        self.lines.append(f"  {kind} ({n}, {', '.join(s.name for s in sc[:few])});")
        self.signals.append(Signal(n, 1, frozenset().union(*(s.moments for s in sc)), True))

    def task(self):
        """A clocked block that calls a task; a named event, and who waits for it."""
        r = self.r
        clock = r.choice(self.clocks)
        sc = self.readable(clock.moments)
        n, w, t = self.new("r"), self.width(), self.new("task")
        self.declare("reg", n, w, self.begin(n, 1))
        self.decl.append(f"  task {t}(input [{w - 1}:0] x, input y); begin if (y) {n} <= x; else {n} <= {self.expr(sc, 1)}; end endtask")
        self.lines.append(f"  always @(posedge {clock.name}) {t}({self.expr(sc)}, {self.cond(sc)});")
        self.signals.append(Signal(n, w, {(p, l + 1) for p, l in clock.moments}))
        if r.random() < .4:
            e, m = self.new("ev"), self.new("r")
            self.decl.append(f"  event {e};")
            self.declare("reg", m, w, self.begin(m, 2))
            self.lines.append(f"  always @(negedge {clock.name}) if ({self.cond(sc)}) -> {e};\n  always @({e}) {m} <= {self.expr(sc)};")
            self.signals.append(Signal(m, w, {(p, l + 1) for p, l in clock.moments}))

    def loop(self):
        """Loops with a loop variable that several blocks may share: each sets it before it reads it."""
        r = self.r
        if "  integer i, j;" not in self.decl:
            self.decl.append("  integer i, j;")
        clock = r.choice(self.clocks)
        sc = self.readable(clock.moments)
        n, w = self.new("r"), r.choice([8, 16, 33])
        self.declare("reg", n, w, self.begin(n, 3))
        i = r.choice("ij")
        self.lines.append(f"  always @(posedge {clock.name}) for ({i} = 0; {i} < {r.choice([3, w, w])}; {i} = {i} + 1) {f'if ({self.cond(sc)}) ' if r.random() < .5 else ''}"
                          f"{n}[{i}] <= {r.choice([f'{n}[{w - 1} - {i}]', self.leaf(sc) + f' ^ {i}', self.expr(sc, 1)])};")
        self.signals.append(Signal(n, w, {(p, l + 1) for p, l in clock.moments}))

    def text(self):
        r = self.r
        kinds = [self.clocked] * 6 + [self.assign] * 4 + [self.full] * 2 + [self.latch, self.short, self.late, self.clock, self.thread, self.rare, self.table, self.gates, self.task, self.loop]
        if r.random() < .35:     # most designs have few kinds: then more of each meets
            kinds = r.sample(kinds, 4) + [self.clocked]
        for _ in range(r.randrange(3, 14)):
            r.choice(kinds)()
        r.shuffle(self.lines)
        # What is looked at: at phase LOOK everything has settled.
        outs = r.sample(self.signals[4:], min(len(self.signals) - 4, r.randrange(1, 7))) or self.signals[:1]
        self.outs = outs
        ports = ", ".join(f"output [{s.width - 1}:0] o{i}" for i, s in enumerate(outs))
        head = f"`timescale 1ns/1ps\nmodule dut(input c0, input c1, input rst, input en, input [2:0] sel, input [7:0] a, input [{self.signals[1].width - 1}:0] b, {ports});\n  parameter P = 0;\n"
        links = "".join(f"  assign o{i} = {s.name}{r.choice(['', '', ' ^ P'])};\n" for i, s in enumerate(outs))
        return head + "\n".join(self.decl) + "\n" + "\n".join(self.lines) + "\n" + links + "endmodule\n"


def source(seed):
    r = random.Random(seed * 7919 + 11)
    d = Dut(r)
    dut = d.text()
    n = r.choice([1, 1, 1, 2, 3, 5])
    bw = d.signals[1].width
    s = ("// prints\n" if d.prints else "") + ("// race\n" if d.declared else "")
    s += dut + f"module top;\n  reg c0, c1, rst, en; reg [2:0] sel; reg [7:0] a; reg [{bw - 1}:0] b; integer k, seed;\n"
    for i in range(n):
        s += "".join(f"  wire [{o.width - 1}:0] q{i}_{j};\n" for j, o in enumerate(d.outs))
        inputs = ["en", "sel", "a", "b"] if not i else [r.choice(["en", "~en", "1'b1"]), r.choice(["sel", "~sel"]), r.choice(["a", "a + 8'd%d" % i, "8'h3c"]), "b"]
        s += f"  dut #(.P({r.randrange(3)})) u{i}(c0, c1, rst, {', '.join(inputs)}, {', '.join(f'q{i}_{j}' for j in range(len(d.outs)))});\n"
    show = 'show(0);' if r.random() < .3 else "show(1);"
    fmt = " ".join("%h" for _ in range(n * len(d.outs)))
    s += f"  task show(input all); if (all) $display(\"%0t {fmt}\", $time, {', '.join(f'q{i}_{j}' for i in range(n) for j in range(len(d.outs)))}); endtask\n"
    # Two clocks that never meet: c0 at 5 and 15 of every 20, c1 at 2 of the tens.
    s += f"  initial begin #5 c0 = {r.choice('01')}; forever #10 c0 = ~c0; end\n"
    s += f"  initial begin #12 c1 = {r.choice('01')}; forever #{r.choice([10, 20, 30, 70])} c1 = ~c1; end\n"
    turns = r.choice([8, 40, 120, 300])
    seldom = r.choice([1, 1, 3, 10])
    drive = []
    for v, w in (("en", 1), ("sel", 3), ("a", 8), ("b", bw)):
        how = r.random()
        if how < .75:
            drive.append(f"if (k % {r.choice([1, 1, seldom, 7])} == 0) {v} {r.choice(['=', '=', '<='])} $random(seed);")
        elif how < .9:
            drive.append(f"{v} = {v} + 1; {v} = {v} - 1;" if r.random() < .3 else f"{v} = k;")
        if r.random() < .06:
            drive.append(f"if (k == {r.randrange(4, 30)}) {v} = {r.choice([chr(39) + 'bx', chr(39) + 'bz'])};")
    if r.random() < .5:
        drive.append(f"if (k % {r.choice([5, 17, 60])} == 4) rst = ~rst;")
    for p in d.pokes:
        i = r.randrange(n)
        drive.append(f"if (k % {r.choice([3, 11, 50])} == 2) u{i}.{p.name} = {r.choice(['k', '$random(seed)', '0', p.name and f'u{i}.{p.name} + 1'])};")
    held = [x for x in d.signals[4:] if x.moments <= {(C0, 1), (C1, 1), (B, 0)} and (B, 0) in x.moments]
    if held and r.random() < .15:
        x, at = r.choice(held), r.randrange(3, 20)
        drive.append(f"if (k == {at}) force u0.{x.name} = {r.choice(['0', 'a', '~0'])}; if (k == {at + r.randrange(1, 15)}) release u0.{x.name};")
    r.shuffle(drive)
    s += f"""  initial begin
    seed = {seed}; rst = {r.choice(['1', '1', '0'])}; #1 {r.choice(['', 'en = 1; a = 0; sel = 0; b = 0;'])}
    #7;
    for (k = 0; k < {turns}; k = k + 1) begin
      {(chr(10) + '      ').join(drive)}
      {'if (k == 3) rst = 0;' if r.random() < .8 else ''}
      #3 {f'if (k % {seldom} == 0)' if seldom > 1 else ''} {show}
      #7;
    end
    show(1);
    $finish;
  end
"""
    # A thread that looks in the middle of a time step: at what cannot change just then.
    if r.random() < .25:
        mid = [(j, o) for j, o in enumerate(d.outs) if (C0, 0) not in o.moments]
        if mid:
            j, o = r.choice(mid)
            s = s.replace("// prints\n", "")
            s = "// prints\n" + s + f"  always @(posedge c0) {r.choice(['', '#0 '])}if (k % 4 == 1) $display(\"M %0t %h\", $time, q0_{j});\n"
    if r.random() < .15:         # (a net may change and change back within a time step, or not: it prints then, or not)
        j = r.randrange(len(d.outs))
        s = s.replace("// prints\n", "")
        s = "// prints\n// race\n" + s + f"  initial $monitor(\"W %0t %h\", $time, q0_{j});\n"
    return s + "endmodule\n"


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
