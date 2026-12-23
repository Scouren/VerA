"""Random synthesizable Verilog for tools/rtlil_check.py: one module (and a parameterized one
below it) per seed, made of what IEEE 1364.1 calls synthesizable.

Everything has an initial value and no expression that others read can be x, so a two-state
netlist has to agree with the simulation in every bit. The wires `sink<n>`, which nothing
reads, are where selects outside a vector, divisions by zero and x digits appear: there the
netlist has to agree in every bit the simulation knows.
"""
import random


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.clean = True
        self.out, self.funcs = [], []
        self.n = 0

    def pick(self, xs):
        return self.r.choice(xs)

    def chance(self, p):
        return self.r.random() < p

    def name(self, p):
        self.n += 1
        return f"{p}{self.n}"

    # ---- expressions: sigs is [(name, width, signed, kind)]
    def literal(self, w=None):
        w = w or self.r.randint(1, 10)
        v = self.r.getrandbits(w)
        k = self.r.randint(0, 5)
        if k == 0:
            return str(self.r.randint(0, 40))
        if k == 1:
            return f"(-{self.r.randint(1, 20)})"
        s = self.pick(["", "", "s"])
        if k == 2:
            return f"{w}'{s}h{v:x}"
        if k == 3:
            return f"{w}'{s}d{v}"
        if not self.clean and self.chance(0.1):
            return f"{w}'b" + "".join(self.pick("01x") for _ in range(w))
        return f"{w}'{s}b{v:b}"

    def index(self, n, d, sigs):
        """An index below n when the design is clean (n is a power of two then)."""
        if self.clean:
            bits = n.bit_length() - 1
            return f"{{{self.sized(bits, d, sigs)}}}" if bits else "1'b0"
        return self.expr(d, sigs)

    def sized(self, w, d, sigs):
        """An expression of exactly w bits: its low bits through a shift and a mask."""
        s = [x for x in sigs if x[3] != "mem" and x[1] >= w]
        if s and self.chance(0.7):
            x = self.pick(s)
            lo = self.r.randint(0, x[1] - w)
            return x[0] if x[1] == w else f"{x[0]}[{lo + w - 1}:{lo}]" if w > 1 else f"{x[0]}[{lo}]"
        return f"{w}'d{self.r.getrandbits(w)}"

    def exponent(self, sigs):
        x = self.sized(2, 0, sigs)
        return f"{{{x}}}" if self.clean else x   # 0 to a negative power is x

    def leaf(self, d, sigs):
        s = self.pick(sigs) if sigs and self.chance(0.85) else None
        if s is None:
            return self.literal()
        name, w, _, kind = s
        if kind == "mem":
            return f"{name}[{self.index(w[1], 0, [x for x in sigs if x[3] != 'mem'])}]"
        if w == 1 or self.chance(0.55):
            return name
        k = self.r.randint(0, 3)
        rest = [x for x in sigs if x[3] != "mem"]
        if k == 0:
            return f"{name}[{self.r.randint(0, w - 1)}]"
        if k == 1:
            hi = self.r.randint(0, w - 1)
            return f"{name}[{hi}:{self.r.randint(0, hi)}]"
        if k == 2 and (not self.clean or w & (w - 1) == 0):
            return f"{name}[{self.index(w, 0, rest)}]"
        if k == 3 and not self.clean:
            return f"{name}[{self.expr(0, rest)} {self.pick(['+:', '-:'] if self.disable else ['+:'])} {self.r.randint(1, w)}]"
        return name

    def expr(self, d, sigs):
        if d <= 0 or self.chance(0.12):
            return self.leaf(d, sigs)
        e = lambda: self.expr(d - 1, sigs)   # noqa: E731
        k = self.r.randint(0, 19)
        if k < 5:
            return f"({e()} {self.pick(['+', '-', '*', '&', '|', '^', '~^', '+', '-'])} {e()})"
        if k == 5:
            return f"({e()} {self.pick(['<', '<=', '>', '>=', '==', '!='] + ['===', '!=='] * self.clean)} {e()})"
        if k == 6:
            return f"({e()} {self.pick(['&&', '||'])} {e()})"
        if k == 7:
            return f"({self.pick(['~', '-', '!', '&', '|', '^', '~&', '~|', '~^', '+'])}{e()})"
        if k in (8, 9):
            return f"({e()} {self.pick(['<<', '>>', '<<<', '>>>'])} {self.sized(self.r.randint(1, 4), 0, sigs)})"
        if k in (10, 11):
            return f"({e()} ? {e()} : {e()})"
        if k == 12:
            return "{" + ", ".join(self.closed(d - 1, sigs) for _ in range(self.r.randint(1, 3))) + "}"
        if k == 13:
            return f"{{{self.r.randint(1, 3)}{{{self.closed(d - 1, sigs)}}}}}"
        if k == 14:
            return f"{self.pick(['$signed', '$unsigned'])}({e()})"
        if k == 15:
            op = self.pick(["/", "%"])
            return f"({e()} {op} {f'({self.sized(4, 0, sigs)} | 4' + chr(39) + 'd1)' if self.clean else e()})"
        if k == 16 and self.funcs:
            f, args = self.pick(self.funcs)
            return f"{f}({', '.join(e() for _ in range(args))})"
        if k == 17:
            base = self.pick(["2", "3", "4'd2"] + [self.sized(3, 0, sigs)] * self.disable)
            return f"({base} ** {self.pick(['2', '3', self.exponent(sigs)] if self.disable else ['2', '3'])})"
        return self.leaf(d, sigs)

    def closed(self, d, sigs):
        """An operand of a concatenation: it has a size of its own."""
        s = [x for x in sigs if x[3] != "mem"]
        k = self.r.randint(0, 3)
        if k == 0 and s:
            return self.pick(s)[0]
        if k == 1:
            w = self.r.randint(1, 6)
            return f"{w}'h{self.r.getrandbits(w):x}"
        if k == 2:
            return f"({self.expr(d, sigs)} {self.pick(['==', '<', '!='])} {self.expr(d, sigs)})"
        return self.sized(self.r.randint(1, 4), 0, sigs)

    # ---- statements: targets is [(name, width)]
    def target(self, ts, sigs):
        name, w = self.pick(ts)
        rest = [x for x in sigs if x[3] != "mem"]
        k = self.r.randint(0, 9)
        if w > 1 and k == 0:
            return f"{name}[{self.r.randint(0, w - 1)}]"
        if w > 1 and k == 1:
            hi = self.r.randint(0, w - 1)
            return f"{name}[{hi}:{self.r.randint(0, hi)}]"
        if w > 1 and k == 2:   # an index outside the vector is known: nothing is written
            return f"{name}[{self.pick([self.sized(self.r.randint(1, 5), 0, rest), self.expr(1, rest)])}]"
        if w > 1 and k in (3, 5):
            return f"{name}[{self.pick([self.sized(self.r.randint(1, 5), 0, rest), self.expr(1, rest)])} {self.pick(['+:', '-:'] if self.disable else ['+:'])} {self.r.randint(1, w)}]"
        if k == 4 and len(ts) > 1 and self.disable:
            a, b = self.r.sample(ts, 2)
            return f"{{{a[0]}, {b[0]}}}"
        return name

    def statement(self, d, ts, sigs, op, mems=(), loops=True):
        """One statement as lines."""
        k = self.r.randint(0, 11) if d > 0 else 0
        sub = lambda: self.block(d - 1, ts, sigs, op, mems, loops)   # noqa: E731
        o = op if op != "mix" else self.pick(["=", "<="])
        if k <= 3:
            if mems and self.chance(0.25):
                m, (w, n) = self.pick(list(mems))
                part = f"[{self.r.randint(0, w - 1)}]" if w > 1 and self.chance(0.2) else ""
                return [f"{m}[{self.index(n, 0, [x for x in sigs if x[3] != 'mem'])}]{part} <= {self.expr(2, sigs)};"]
            return [f"{self.target(ts, sigs)} {o} {self.expr(3, sigs)};"]
        if k <= 6:
            out = [f"if ({self.expr(2, sigs)})"] + sub()
            return out + ["else"] + sub() if self.chance(0.6) else out
        if k <= 8:
            w = self.r.randint(1, 4)
            kw = self.pick(["case", "case", "casez", "casex"])
            out = [f"{kw} ({self.sized(w, 0, sigs)})"]
            for _ in range(self.r.randint(1, 6)):
                items = []
                for _ in range(self.pick([1, 1, 1, 2])):
                    items.append(f"{w}'b" + "".join(self.pick("01" + ("?" if kw != "case" else "")) for _ in range(w)))
                out += [", ".join(items) + ":"] + sub()
            if self.chance(0.6):
                out += ["default:"] + sub()
            return out + ["endcase"]
        if k == 9 and loops:
            name, w = self.pick(ts)
            i, label = "i", self.name("loop")
            body = [f"{name}[i] {o} {self.expr(2, sigs)};" if w > 1 else f"{name} {o} {self.expr(2, sigs)};"]
            if self.disable and self.chance(0.4):
                body.append(f"if ({self.expr(1, sigs)}) disable {label};")
            body.append(f"{self.target(ts, sigs)} {o} {self.expr(1, sigs + [(i, 32, True, 'int')])};")
            return [f"begin : {label}", f"for (i = 0; i < {w}; i = i + 1) begin"] + body + ["end", "end"]
        if k == 10:
            return sub()
        return [f"{self.target(ts, sigs)} {o} {self.expr(2, sigs)};"]

    def block(self, d, ts, sigs, op, mems=(), loops=True):
        out = ["begin"]
        for _ in range(self.r.randint(1, 3)):
            out += self.statement(d, ts, sigs, op, mems, loops)
        return out + ["end"]

    # ---- the module
    def rng(self, w):
        return f"[{w - 1}:0] " if w > 1 else ""

    def width(self):
        return self.pick([1, 1, 2, 4, 8, 8, 16, 3, 5, 7, 11])

    def sub(self):
        n = self.n
        self.out += [f"module leaf{n} #(parameter W = 4, parameter signed [7:0] K = 3) (input clk, input [W-1:0] a, input signed [W-1:0] b, output [W-1:0] y, output reg [W:0] z);",
                     "  genvar g;", "  wire [W-1:0] t;",
                     "  generate for (g = 0; g < W; g = g + 1) begin : bitwise",
                     f"    assign t[g] = a[g] {self.pick(['^', '&', '|'])} b[W - 1 - g];",
                     "  end", "  if (W > 4) begin : big", f"    assign y = t {self.pick(['+', '-', '^'])} K;", "  end else begin : little",
                     f"    assign y = t {self.pick(['&', '+', '|'])} (K >>> 1);", "  end endgenerate",
                     "  initial z = 0;", f"  always @({self.pick(['posedge', 'negedge'])} clk) z <= {{1'b0, a}} {self.pick(['+', '-', '*'])} b;", "endmodule"]
        return f"leaf{n}"

    def make(self, name):
        leaf = self.sub()
        r, o = self.r, []
        inputs = [(f"in{i}", self.width(), self.chance(0.3), "in") for i in range(r.randint(2, 5))]
        sigs = list(inputs)
        ports = ["input clk", "input rst", "input rst_n", "input en"]
        ports += [f"input {'signed ' if s else ''}{self.rng(w)}{n}" for n, w, s, _ in inputs]
        outs, regs, groups = [], [], []
        # Registers first: everything may read them.
        for g in range(r.randint(1, 3)):
            group = []
            for _ in range(r.randint(1, 3)):
                q = (self.name("q"), self.width(), self.chance(0.3), "reg")
                group.append(q)
                regs.append(q)
            groups.append(group)
        mems = []
        if self.chance(0.6):
            mems.append((self.name("mem"), (self.width(), self.pick([2, 4, 8, 16]))))
        sigs += regs + [(m, shape, False, "mem") for m, shape in mems]
        for n, w, s, _ in regs:
            o.append(f"reg {'signed ' if s else ''}{self.rng(w)}{n};")
        for m, (w, n) in mems:
            o.append(f"reg {self.rng(w)}{m} [0:{n - 1}];")
            o.append(f"initial for (k = 0; k < {n}; k = k + 1) {m}[k] = k * {r.randint(1, 9)};")
        # A function.
        f = self.name("f")
        a, b, w = self.width(), self.width(), self.width()
        fs = [("a", a, False, "v"), ("b", b, True, "v")]
        o += [f"function {self.pick(['', 'automatic '])}{self.pick(['', 'signed '])}{self.rng(w)}{f};", f"input {self.rng(a)}a; input signed {self.rng(b)}b; reg {self.rng(w)}t; integer i;",
              "begin", f"t = {self.expr(2, fs)};", f"{f} = 0;"] + self.block(1, [("t", w), (f, w)], fs + [("t", w, False, "v")], "=") + [f"{f} = {f} ^ t;", "end", "endfunction"]
        self.funcs.append((f, 2))
        # Combinational signals, each from what comes before it.
        for _ in range(r.randint(1, 5)):
            w, s = self.width(), self.chance(0.3)
            decl = f"{'signed ' if s else ''}{self.rng(w)}"
            k = r.randint(0, 5)
            c = self.name("c")
            if k <= 2:
                o.append(f"wire {decl}{c} = {self.expr(4, sigs)};")
            elif k == 3 and w > 1:
                cut = r.randint(1, w - 1)
                o += [f"wire {decl}{c};", f"assign {c}[{w - 1}:{cut}] = {self.expr(2, sigs)};", f"assign {c}[{cut - 1}:0] = {self.expr(2, sigs)};"]
            elif k == 4:
                w = self.pick([4, 5, 8])
                y, z = self.name("c"), self.name("z")
                arg = lambda: self.expr(1, sigs) if self.disable else self.sized(w, 0, sigs)   # noqa: E731
                o += [f"wire [{w - 1}:0] {c}; wire [{w}:0] {z};",
                      f"{leaf} #(.W({w}){self.pick(['', ', .K(-5)'])}) {y} (.clk(clk), .a({arg()}), .b({arg()}), .y({c}), .z({z}));"]
                sigs.append((z, w + 1, False, "wire"))
                s = False
            else:
                o.append(f"reg {decl}{c};")
                star = self.pick(["always @*", "always @(*)"])
                o += [star, f"begin : {self.name('b')}", "integer i;", f"{c} = in0 ^ {self.expr(2, sigs)};"] + self.block(2, [(c, w)], sigs + [(c, w, s, 'reg')], "=") + ["end"]
            sigs.append((c, w, s, "wire"))
        # Clocked processes.
        inits = []
        for group in groups:
            ts = [(n, w) for n, w, _, _ in group]
            kind = r.randint(0, 3)
            edge = self.pick(["posedge", "posedge", "negedge"])
            zero = [f"{n} <= {r.getrandbits(w)};" for n, w in ts]
            op = "<="
            body = self.block(3, ts, sigs, op, mems if kind != 1 and group is groups[0] else ())
            wrap = lambda b: [f"begin : {self.name('p')}", "integer i;"] + b + ["end"]   # noqa: E731
            if self.clean and kind < 2:   # not one x, also before the first reset
                inits += [f"{n} = {r.getrandbits(w)};" for n, w in ts]
            if kind == 0:
                o += [f"always @({edge} clk)"] + wrap(["if (rst) begin"] + zero + ["end else"] + body)
            elif kind == 1:
                neg = self.chance(0.6)
                o += [f"always @({edge} clk or {'negedge rst_n' if neg else 'posedge rst'})"] + wrap([f"if ({self.pick(['!rst_n', '~rst_n', 'rst_n == 0']) if neg else 'rst'}) begin"] + zero + ["end else"] + body)
            elif kind == 2:
                inits += [f"{n} = {r.getrandbits(w)};" for n, w in ts]
                o += [f"always @({edge} clk)"] + wrap(body)
            else:   # a variable with `=` for the process's own use
                t, w = self.name("v"), self.width()
                inits += [f"{n} = 0;" for n, _ in ts + [(t, 0)]]
                o.append(f"reg {self.rng(w)}{t};")
                local = sigs + [(t, w, False, "reg")]
                o += [f"always @({edge} clk)"] + wrap([f"{t} = {self.expr(2, sigs)};"] + self.block(1, [(t, w)], local, "=") + self.block(2, ts, local, "<="))
        if self.chance(0.4):   # a latch
            l, w = self.name("l"), self.width()
            inits.append(f"{l} = 0;")
            o += [f"reg {self.rng(w)}{l};", "always @*", f"if (en) {l} = {self.expr(2, [s for s in sigs if s[3] != 'mem'])};"]
            sigs.append((l, w, False, "reg"))
        if inits:
            o += ["initial begin"] + inits + ["end"]
        for i in range(r.randint(1, 3)):
            w = self.width()
            ports.append(f"output {self.rng(w)}out{i}")
            o.append(f"assign out{i} = {self.expr(3, sigs)};")
        funcs, self.clean, self.funcs = self.funcs, False, []   # an `if` on x in a function is no matter of value
        for _ in range(r.randint(0, 3)):
            w = self.width()
            o.append(f"wire {self.pick(['', 'signed '])}{self.rng(w)}{self.name('sink')} = {self.expr(4, sigs)};")
        self.clean, self.funcs = True, funcs
        x = self.name("all")
        ports.append(f"output {x}")
        o.append(f"assign {x} = ^{{{', '.join(s[0] for s in sigs if s[3] != 'mem')}}};")
        self.out += [f"module {name}({', '.join(ports)});", "integer k;"] + o + ["endmodule"]
        return "\n".join(self.out) + "\n"


def design(seed, yosys=False):
    """`yosys`: only what its Verilog front end takes and can be proven (no `disable`, no
    exponent that is a signal, no concatenated targets, no `-:` targets that may begin below
    the vector (it loses the bits that are inside), no expression on a port that the port's
    size would widen (it does not: IEEE 1364-2005 12.3.9.1 makes it an assignment)."""
    g = Gen(seed)
    g.disable = not yosys
    return g.make("dut")
