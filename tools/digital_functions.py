#!/usr/bin/env python3
"""Random clocked designs made of functions, tasks and loops (tools/digital_fuzz.py --kind functions).

    tools/digital_functions.py SEED

Functions with and without `automatic`, that call one another, with loops
over bits, `case`, a result that some path leaves out, module variables read inside; tasks with outputs in clocked blocks; the same function called from
several blocks, twice in one expression, from `assign` and `always @*`; nets and arrays of nets driven in
parts, one part with a call and another without; tables, with a default and without. No races.
"""
import random
import sys

W = [1, 4, 8, 8, 16, 32, 32, 40, 72]


class Design:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.funcs = []   # name, result width, argument widths
        self.tasks = []
        self.race = False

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
            self.race = True
        for a, x in locs:
            if r.random() < 0.97 or not auto:   # (a static one would keep its value from call to call: how many there are, nobody says)
                out.append(f"      {a} = {self.expr(sc, x, 2)};")
            sc.append((a, x))
        if r.random() < 0.95 or not auto:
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
        blocks = r.random() < 0.5   # calls in clocked blocks too, or in nets alone
        regs = [(f"r{i}", r.choice(W)) for i in range(r.randrange(3, 7))]
        nets = [(f"n{i}", r.choice(W)) for i in range(r.randrange(2, 5))]
        combs = [(f"c{i}", r.choice(W)) for i in range(r.randrange(1, 4))]
        ins = [("x", 32), ("y", 8), ("e", 1)]
        t = ["module dut(input clk, input rst, input [31:0] x, input [7:0] y, input e, output [31:0] q);"]
        t += [f"  reg [{w - 1}:0] {n};" for n, w in regs] + [f"  wire [{w - 1}:0] {n};" for n, w in nets] + [f"  reg [{w - 1}:0] {n};" for n, w in combs] + ["  reg [15:0] shared;"]
        for i in range(r.randrange(2, 5)):
            t.append(self.function(i, regs[:2]))
        for i in range(r.randrange(0, 3) if blocks else 0):
            t.append(self.task(i))
        sc = regs + ins
        for n, w in nets:
            if w > 3 and r.random() < 0.4:   # by parts: one of them with calls, one without
                cut = r.randrange(1, w)
                b = self.expr(sc, w - cut, 2, False)
                part = [f"  assign {n}[{w - 1}:{cut}] = {self.expr(sc, w - cut, 3)};", f"  assign {n}[{cut - 1}:0] = {self.expr(sc, cut, 2, False)};"]
                if r.random() < 0.5:
                    part = [f"  assign {n}[{w - 1}:{cut}] = {b};", f"  assign {n}[{cut - 1}:0] = {self.expr(sc, cut, 3)};"]
                r.shuffle(part)
                t += part
            else:
                t.append(f"  assign {n} = {self.expr(sc, w, 3)};")
            sc = sc + [(n, w)]
        if r.random() < 0.4:   # an array of nets, an element or a part of one at a time, read by a variable index
            w, depth = r.choice([4, 8, 16]), r.choice([2, 4])
            t.append(f"  wire [{w - 1}:0] av [0:{depth - 1}]; wire [{w - 1}:0] pick = av[y[{1 if depth == 4 else 0}:0]];")
            for i in range(depth):
                if i and r.random() < 0.4:
                    t.append(f"  assign av[{i}][{w - 1}:2] = {self.expr(sc, w - 2, 2, r.random() < 0.5)}; assign av[{i}][1:0] = av[{i - 1}][{w - 1}:{w - 2}] ^ {self.expr(sc, 2, 1, r.random() < 0.5)};")
                else:
                    t.append(f"  assign av[{i}] = {f'av[{i - 1}] + ' if i and r.random() < 0.6 else ''}{self.expr(sc, w, 2, r.random() < 0.5)};")
            sc = sc + [("pick", w)]
        if r.random() < 0.5:   # stages between flip-flop modules in the elements or parts of one net, some of them through a function
            w, k, flat = r.choice([4, 8, 16]), r.randrange(3, 7), r.random() < 0.5
            at = (lambda i: f"s[{i * w + w - 1}:{i * w}]") if flat else (lambda i: f"s[{i}]")
            t.append(f"  wire [{k * w - 1}:0] s;" if flat else f"  wire [{w - 1}:0] s [0:{k - 1}];")
            t.append(f"  assign {at(0)} = {self.expr(sc, w, 1, False)};")
            for i in range(1, k):
                f, fw, args = r.choice(self.funcs)
                t.append(f"  wire [{w - 1}:0] sd{i}, st{i}; assign st{i} = {at(r.randrange(i))};")
                call = f"{f}({', '.join([f'st{i}'] + [r.choice(['x', 'y', f'st{i}', 'r0']) for _ in args[1:]])})"
                t.append(f"  assign sd{i} = {call if r.random() < 0.4 else f'st{i}' + r.choice(['', ' + 1', ' ^ y'])};")
                t.append(f"  ff #({w}) sf{i}(clk, rst, {r.choice(['e', chr(49) + chr(39) + 'b1', 'y[0]'])}, sd{i}, {at(i)});" if r.random() < 0.8 else f"  assign {at(i)} = sd{i};")
            t.append(f"  wire [{w - 1}:0] last = {at(k - 1)};")
            sc = sc + [("last", w)]
        for i in range(r.choice([0, 0, 1, 2])):   # a table: every value named, often without a default: it keeps its value at an unknown selector
            w, ow = r.choice([2, 3, 4, 5]), r.choice([1, 4, 8, 16])
            some = [f"{w}'d{v}" if r.random() < 0.97 else f"{w}'d{r.randrange(1 << w)}" for v in range(1 << w)] if r.random() < 0.5 else [str(v) for v in range(1 << w)]
            r.shuffle(some)
            of = " + ".join(x for x, _ in (r.sample(regs, min(2, len(regs))) if r.random() < 0.7 else [r.choice(sc)]))
            # Some have a second output, set in every arm or in some of them (then set before, too).
            two = r.choice([0, 0, 1, 2])
            u = lambda: f"tc{i} = {ow}'h{r.getrandbits(ow):x};"
            one = lambda: f"tb{i} = {ow}'h{r.getrandbits(ow):x};"
            arm = lambda: one() if not two or (two == 2 and r.random() < 0.6) else f"begin {one()} {u()} end" if r.random() < 0.5 else f"begin {u()} {one()} end"
            arms = " ".join(f"{v}: {arm()}" for v in some)
            rest = f" default: {arm()}" if r.random() < 0.3 else ""
            t.append(f"  reg [{ow - 1}:0] tb{i}{f', tc{i}' if two else ''}; wire [{w - 1}:0] ts{i}; assign ts{i} = {of}; always @* {f'begin {u()} ' if two == 2 else ''}case (ts{i}) {arms}{rest} endcase{' end' if two == 2 else ''}")
            sc = sc + [(f"tb{i}", ow)] + ([(f"tc{i}", ow)] if two else [])
        for n, w in combs:
            t.append(f"  integer k{n}, m{n};")   # (its own: `@*` waits for them)
            t.append(f"  always @* begin {n} = {self.expr(sc, w, 2)}; {self.body(sc + [(n, w)], [(n, w)], 2, [f'k{n}', f'm{n}']) if r.random() < 0.6 else ''} end")
            sc = sc + [(n, w)]
        t.append("  always @(posedge clk) if (rst) shared <= 0;" + (" else begin " + " ".join(f"if ({self.expr(ins, 1, 1, False)}) begin {n}(x, tmp{i}); hold{i} <= tmp{i}; end" for i, (n, _, _) in enumerate(self.tasks)) + " end" if self.tasks else ""))
        for i, (_, _, wo) in enumerate(self.tasks):
            t.insert(1, f"  reg [{wo - 1}:0] hold{i}, tmp{i};")
            sc.append((f"hold{i}", wo))
        for n, w in regs:
            s = f"{n} <= {self.expr(sc, w, 3, blocks)};"
            if r.random() < 0.08:   # unknown bits now and then
                s += f" if (x[4:0] == 5'd{r.randrange(32)}) {n}[{r.randrange(w)}] <= 1'bx;"
                s = f"begin {s} end"
            if w > 1 and r.random() < 0.25:
                v = "k" + n
                t.append(f"  integer {v};")
                s = f"for ({v} = 0; {v} < {w}; {v} = {v} + 1) {n}[{v}] <= {self.expr(sc, 1, 2, blocks)};"
                if (at := r.random()) < 0.3:   # left early, or a turn skipped
                    turn = f"{n}[{v}] <= {self.expr(sc, 1, 1, blocks)}; if ({self.expr(sc, 1, 1, blocks)}) disable l{n}; {n}[{w - 1} - {v}] <= {self.expr(sc, 1, 1, blocks)};"
                    head = f"for ({v} = 0; {v} < {w}; {v} = {v} + 1)"
                    s = f"begin : l{n} {head} begin {turn} end end" if at < 0.15 else f"{head} begin : l{n} {turn} end"
            if r.random() < 0.4:
                s = f"if ({self.expr(sc, 1, 1, blocks)}) {s}"
            t.append(f"  always @(posedge clk) if (rst) {n} <= {w}'h{r.getrandbits(w):x}; else {s}")
        t.append("  assign q = " + " ^ ".join(n for n, _ in regs + nets + combs) + " ^ shared;")
        t.append("endmodule")
        n = r.randrange(30, 120)
        t.append("module ff #(parameter W = 1)(input clk, input rst, input en, input [W-1:0] d, output reg [W-1:0] q); always @(posedge clk) if (rst) q <= 1; else if (en) q <= d; endmodule")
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
        if self.race:
            t.append("// race: a function reads a register that wakes none of its callers")
        return "\n".join(x for x in t if x) + "\n"


def source(seed):
    return Design(seed).source()


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.stdout.write(source(int(sys.argv[1])))
