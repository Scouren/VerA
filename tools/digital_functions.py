#!/usr/bin/env python3
"""Random clocked designs made of functions, tasks and loops (tools/digital_fuzz.py --kind functions).

    tools/digital_functions.py SEED

They aim at src/dig/rewrite.h: functions with and without `automatic`, that call one another, with loops
over bits, `case`, a result that some path leaves out, variables that keep their values from call to
call, module variables read inside; tasks with outputs in clocked blocks; the same function called from
several blocks, twice in one expression, from `assign` and `always @*`. No races.
"""
import random
import sys

W = [1, 4, 8, 8, 16, 32, 32, 40, 72]


class Design:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.funcs = []   # name, result width, argument widths
        self.tasks = []

    def const(self, w):
        r = self.r
        if r.random() < 0.006:
            return f"{w}'b" + "".join(r.choice("01xz") for _ in range(min(w, 8))).rjust(1, "0")
        return f"{w}'h{r.getrandbits(w):x}"

    def expr(self, sc, w, depth, calls=True):
        r = self.r
        if depth == 0 or r.random() < 0.15:
            if r.random() < 0.15:
                return self.const(w)
            n, nw = r.choice(sc)
            k = r.random()
            if nw > 1 and k < 0.25:
                return f"{n}[{r.randrange(nw)}]"
            if nw >= 8 and k < 0.4:
                lo = r.randrange(nw - 3)
                return f"{n}[{min(nw - 1, lo + r.randrange(1, 8))}:{lo}]"
            if nw == 8 and k < 0.5:
                i, iw = r.choice(sc)
                return f"{n}[{i}[{min(iw, 3) - 1}:0]]" if iw > 1 else n
            return n
        k = r.random()
        if calls and self.funcs and k < 0.3:
            f, fw, args = r.choice(self.funcs)
            return f"{f}({', '.join(self.expr(sc, a, depth - 1, calls) for a in args)})"
        a, b = self.expr(sc, w, depth - 1, calls), self.expr(sc, w, depth - 1, calls)
        if k < 0.7:
            return f"({a} {r.choice(['+', '-', '^', '&', '|', '^'])} {b})"
        if k < 0.78:
            return f"({self.expr(sc, 1, 1, False)} ? {a} : {b})"
        if k < 0.86:
            return f"({a} {r.choice(['<<', '>>'])} {r.randrange(1, 6)})"
        if k < 0.93:
            return f"{{{a}, {b}}}" if r.random() < 0.5 else f"(~{a})"
        return f"({a} {r.choice(['==', '<', '>=', '!='])} {b})"

    def body(self, sc, own, depth, loops):
        """Statements that write the variables `own`."""
        r = self.r
        n, w = r.choice(own)
        k = r.random()
        if k < 0.45 or depth == 0:
            if w > 1 and r.random() < 0.2:
                return f"{n}[{r.randrange(w)}] = {self.expr(sc, 1, 1)};"
            if len(own) > 1 and r.random() < 0.15:
                m, mw = r.choice([o for o in own if o[0] != n])
                return f"{{{n}, {m}}} = {self.expr(sc, w + mw, 2)};"
            return f"{n} = {self.expr(sc, w, 2)};"
        if k < 0.6:
            return f"if ({self.expr(sc, 1, 1)}) begin {self.body(sc, own, depth - 1, loops)} end" + (f" else begin {self.body(sc, own, depth - 1, loops)} end" if r.random() < 0.6 else "")
        if k < 0.72:
            s, sw = r.choice(sc)
            top = min(sw, 2)
            sel = f"{s}[{top - 1}:0]" if sw > 1 else s
            arms = " ".join(f"{top}'d{i}: begin {self.body(sc, own, depth - 1, loops)} end" for i in range(r.randrange(1, 1 << top)))
            return f"case ({sel}) {arms}" + (f" default: begin {self.body(sc, own, depth - 1, loops)} end" if r.random() < 0.6 else "") + " endcase"
        if k < 0.9 and loops:
            v = loops[0]
            m, mw = r.choice(own)
            s, sw = r.choice(sc)
            c = min(mw, sw)
            shape = r.random()
            if shape < 0.4 and c > 1:
                return f"for ({v} = 0; {v} < {c}; {v} = {v} + 1) {m}[{v}] = {s}[{c - 1} - {v}] ^ {self.expr(sc, 1, 1, False)};"
            if shape < 0.7:
                return f"for ({v} = {r.randrange(4)}; {v} < {r.randrange(4, 9)}; {v} = {v} + 1) begin {self.body(sc, own, depth - 1, loops[1:])} {m} = {m} + {v}; end"
            return f"repeat ({r.randrange(1, 5)}) begin {m} = {{{m}, {m}}} >> 1; {self.body(sc, own, depth - 1, [])} end"
        return self.body(sc, own, depth - 1, loops) + " " + self.body(sc, own, depth - 1, loops)

    def function(self, i, module):
        r = self.r
        f, w = f"f{i}", r.choice(W)
        args = [(f"a{j}", r.choice(W)) for j in range(r.randrange(1, 4))]
        locs = [(f"l{j}", r.choice(W)) for j in range(r.randrange(0, 3))]
        auto = r.random() < 0.4
        out = [f"  function {'automatic ' if auto else ''}[{w - 1}:0] {f};"] + [f"    input [{x - 1}:0] {a};" for a, x in args] + [f"    reg [{x - 1}:0] {a};" for a, x in locs] + ["    integer i, j;", "    begin"]
        sc = list(args)
        if r.random() < 0.15:
            sc += module
        for a, x in locs:
            if r.random() < 0.97:
                out.append(f"      {a} = {self.expr(sc, x, 2)};")
            sc.append((a, x))
        if r.random() < 0.95:
            out.append(f"      {f} = {self.expr(sc, w, 2)};")
        sc.append((f, w))
        for _ in range(r.randrange(0, 4)):
            out.append("      " + self.body(sc, locs + args[:1] + [(f, w)], 2, ["i", "j"]))
        self.funcs.append((f, w, [x for _, x in args]))
        return "\n".join(out + ["    end", "  endfunction"])

    def task(self, i):
        r = self.r
        t, wi, wo = f"t{i}", r.choice(W), r.choice(W)
        out = [f"  task {'automatic ' if r.random() < 0.4 else ''}{t}; input [{wi - 1}:0] x; output [{wo - 1}:0] y; reg [15:0] l; integer i, j;", "    begin", f"      l = {self.expr([('x', wi)], 16, 2)}; y = {self.expr([('x', wi), ('l', 16)], wo, 2)};"]
        for _ in range(r.randrange(0, 3)):
            out.append("      " + self.body([("x", wi), ("l", 16), ("y", wo)], [("l", 16), ("y", wo)], 1, ["i", "j"]))
        if r.random() < 0.3:
            out.append("      shared <= shared + l;")
        self.tasks.append((t, wi, wo))
        return "\n".join(out + ["    end", "  endtask"])

    def source(self):
        r = self.r
        regs = [(f"r{i}", r.choice(W)) for i in range(r.randrange(3, 7))]
        nets = [(f"n{i}", r.choice(W)) for i in range(r.randrange(2, 5))]
        combs = [(f"c{i}", r.choice(W)) for i in range(r.randrange(1, 4))]
        ins = [("x", 32), ("y", 8), ("e", 1)]
        t = ["module dut(input clk, input rst, input [31:0] x, input [7:0] y, input e, output [31:0] q);"]
        t += [f"  reg [{w - 1}:0] {n};" for n, w in regs] + [f"  wire [{w - 1}:0] {n};" for n, w in nets] + [f"  reg [{w - 1}:0] {n};" for n, w in combs] + ["  reg [15:0] shared; integer k, m;"]
        for i in range(r.randrange(2, 5)):
            t.append(self.function(i, regs[:2]))
        for i in range(r.randrange(0, 3)):
            t.append(self.task(i))
        sc = regs + ins
        for n, w in nets:
            t.append(f"  assign {n} = {self.expr(sc, w, 3)};")
            sc = sc + [(n, w)]
        for n, w in combs:
            t.append(f"  always @* begin {n} = {self.expr(sc, w, 2)}; {self.body(sc + [(n, w)], [(n, w)], 2, ['k', 'm']) if r.random() < 0.6 else ''} end".replace("(k ", "(k ", 1))
            sc = sc + [(n, w)]
        t.append("  always @(posedge clk) if (rst) shared <= 0;" + (" else begin " + " ".join(f"if ({self.expr(ins, 1, 1, False)}) {n}(x, {'hold' + str(i)});" for i, (n, _, _) in enumerate(self.tasks)) + " end" if self.tasks else ""))
        for i, (_, _, wo) in enumerate(self.tasks):
            t.insert(1, f"  reg [{wo - 1}:0] hold{i};")
            sc.append((f"hold{i}", wo))
        for n, w in regs:
            s = f"{n} <= {self.expr(sc, w, 3)};"
            if w > 1 and r.random() < 0.25:
                v = "k" + n
                t.append(f"  integer {v};")
                s = f"for ({v} = 0; {v} < {w}; {v} = {v} + 1) {n}[{v}] <= {self.expr(sc, 1, 2)};"
            if r.random() < 0.4:
                s = f"if ({self.expr(sc, 1, 1)}) {s}"
            t.append(f"  always @(posedge clk) if (rst) {n} <= {w}'h{r.getrandbits(w):x}; else {s}")
        t.append("  assign q = " + " ^ ".join(n for n, _ in regs + nets + combs) + " ^ shared;")
        t.append("endmodule")
        n = r.randrange(30, 120)
        t.append(f"""module top;
  reg clk, rst, e; reg [31:0] x; reg [7:0] y; wire [31:0] q; integer i, seed;
  dut u(.clk(clk), .rst(rst), .x(x), .y(y), .e(e), .q(q));
  initial begin
    clk = 0; rst = 1; x = 0; y = 0; e = 0; seed = {r.randrange(1, 9999)};
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    rst = 0;
    for (i = 0; i < {n}; i = i + 1) begin
      x = $random(seed); y = $random(seed); e = $random(seed);
      #5 clk = 1; #5 clk = 0;
      {'if (i % 7 == 3) ' if r.random() < 0.5 else ''}$display("%0d %h", i, q);
    end
    $finish;
  end
endmodule""")
        return "\n".join(x for x in t if x) + "\n"


def source(seed):
    return Design(seed).source()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.stdout.write(source(int(sys.argv[1])))
