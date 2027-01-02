#!/usr/bin/env python3
"""Random designs with delays of their own, for tools/digital_fuzz.py --kind delays.

    tools/digital_delays.py SEED

A netlist of cells with specify blocks beside RTL with `assign #d`, `q <= #d` and gates with delays. Every cell is a
module of its own with delays of its own, in femtoseconds, so that no two changes arrive together but by a chance of one in
thousands: then the standard leaves one result, and the event queue alone is the judge. The kernels do such a design
in steps without delays when nobody can tell (src/dig/settled.cpp). The designs aim at who could:

  * paths: conditional ones, `ifnone`, inputs without one, 1 to 12 delays, PATHPULSE$, pulsestyle_ondetect, showcancelled;
  * what keeps state: clocks over trees, gates, dividers, two ways of different length; asynchronous sets and resets; latches;
    sequential primitives; event controls on delayed nets, and named events that such trigger;
  * $setup, $hold, $setuphold, $recovery, $width, $period, whose notifiers make registers x, and are printed;
  * benches that look at any time after an edge, before and behind every arrival (`scan`: a little later in each cycle),
    that change inputs with the clock, and whose periods are longer or shorter than the longest path.
"""
import random
import re
import sys

GATES = {"not": 1, "buf": 1, "nand": 2, "nor": 2, "and": 2, "or": 2, "xor": 2, "xnor": 2, "nand3": 3, "mux": 3, "aoi": 4}


class Netlist:
    def __init__(self, seed):
        self.r = r = random.Random(seed)
        self.mods, self.body, self.n = [], [], 0
        self.scale = r.choice([1, 1, 1, 3])      # slower cells: the period does not always do
        self.notifiers = []
        self.quick = ["clk"]                     # registers without a delay behind them
        self.clean = r.random() < .6             # every register holds its value a while after the clock
        self.exotic = r.random() < .35           # constructs that keep the design out of the settled steps

    def d(self, lo=.02, hi=.15):
        return f"{self.r.uniform(lo, hi) * self.scale:.6f}"

    def net(self, p="n"):
        self.n += 1
        return f"{p}{self.n}"

    # ---- specify blocks ----
    def delays(self):
        return "(" + ", ".join(self.d() for _ in range(self.r.choice([1, 2, 2, 2, 3, 6, 12]))) + ")"

    def paths(self, ins, out, edge=""):
        r, s = self.r, []
        if r.random() < .15:
            s.append(r.choice(["pulsestyle_ondetect", "showcancelled", "pulsestyle_onevent"]) + f" {out};")
        if r.random() < .15:
            a = sorted([r.uniform(0, .1), r.uniform(0, .1)])
            s.append(f"specparam PATHPULSE$ = ({a[0] * self.scale:.6f}, {a[1] * self.scale:.6f});")
        for i in ins:
            if r.random() < (.06 if self.exotic else 0):
                continue                          # an input without a path: its changes come out at once
            other = r.choice([x for x in ins if x != i] or [None])
            if other and r.random() < .2:         # state-dependent
                s.append(f"if ({other}) ({i} => {out}) = {self.delays()};")
                s.append(f"if (!{other}) ({i} => {out}) = {self.delays()};" if r.random() < .5 else f"ifnone ({i} => {out}) = {self.delays()};")
            else:
                s.append(f"({edge + ' ' if edge and i == 'CK' else ''}{i} {r.choice(['=>', '*>'])} {out}) = {self.delays()};")
        return s

    # ---- cells ----
    def gate(self, ins):
        """One bit, a function of some of these nets, behind a delay."""
        r = self.r
        kind = r.choice([k for k in GATES if GATES[k] <= len(ins)])
        a = r.sample(ins, GATES[kind])
        y, form = self.net(), r.random()
        names = "ABCD"[:len(a)]
        expr = {"mux": "C ? A : B", "aoi": "~((A & B) | (C & D))", "nand3": "~(A & B & C)", "not": "~A", "buf": "A", "nand": "~(A & B)", "nor": "~(A | B)",
                "and": "A & B", "or": "A | B", "xor": "A ^ B", "xnor": "~(A ^ B)"}[kind]
        if form < .6:
            cell = self.net("cell")
            prim = kind.rstrip("3") if kind not in ("mux", "aoi") and r.random() < .6 else None
            logic = f"{prim} (Y, {', '.join(names)});" if prim else f"assign Y = {expr};"
            self.mods.append(f"module {cell}({', '.join(names)}, Y); input {', '.join(names)}; output Y; {logic}\n"
                             f"  specify {' '.join(self.paths(list(names), 'Y'))} endspecify\nendmodule")
            self.body.append(f"wire {y}; {cell} u{y}({', '.join(a)}, {y});")
            return y
        for n, x in zip(names, a):
            expr = expr.replace(n, n.lower() + "@")
        for n, x in zip(names, a):
            expr = expr.replace(n.lower() + "@", x)
        by = r.choice([f"#{self.d()} ", f"#({self.d()}, {self.d()}) ", ""] if form < .9 else [""])
        if by and kind not in ("mux", "aoi") and r.random() < .4:
            self.body.append(f"wire {y}; {kind.rstrip('3')} {by}g{y}({y}, {', '.join(a)});")
        else:
            self.body.append(f"wire {y}; assign {by}{y} = {expr};")
        return y

    def checks(self, reset):
        r, s = self.r, []
        def lim(hi=.03):
            return f"{r.uniform(.001, hi) * self.scale:.6f}"
        nt = ", NT" if r.random() < .8 else ""
        if r.random() < .6:
            s += r.choice([[f"$setup(D, posedge CK, {lim()}{nt});", f"$hold(posedge CK, D, {lim(.02)}{nt});"], [f"$setuphold(posedge CK, D, {lim()}, {lim(.02)}{nt});"]])
        if reset and r.random() < .4:
            s.append(r.choice([f"$recovery(posedge {reset}, posedge CK, {lim()}{nt});", f"$removal(posedge {reset}, posedge CK, {lim()}{nt});"]))
        if r.random() < .3:
            s.append(r.choice([f"$width(posedge CK, {lim(.2)}, 0{nt});", f"$period(posedge CK, {lim(.6)}{nt});"]))
        if self.exotic and r.random() < .1:
            s.append(f"$skew(posedge CK, D, {lim(3)}{nt});")
        return s

    def flop(self, ck, d, resets):
        r = self.r
        q, form = self.net("q"), r.random()
        rst = r.choice([None] + resets) if resets else None
        if form < .35:                            # RTL
            dl = f"#{self.d()} " if self.clean else r.choice(["", f"#{self.d()} "])
            by = f" or negedge {rst}" if rst else ""
            self.body.append(f"reg {q}; always @(posedge {ck}{by}) {f'if (!{rst}) {q} <= {dl}1' + chr(39) + 'b0; else ' if rst else ''}{q} <= {dl}{d};")
            if not dl:
                self.quick.append(q)
            return q
        cell, udp = self.net("ff"), form > .8
        ports = ["D", "CK"] + (["RN"] if rst else [])
        spec = self.paths(ports[1:], "Q", r.choice(["", "", "posedge"])) + self.checks("RN" if rst else None)
        if udp:
            prim = self.net("udp")
            rows = ("0 r 1 ? : ? : 0; 1 r 1 ? : ? : 1; ? n ? ? : ? : -; * ? ? ? : ? : -; ? ? 0 ? : ? : 0; ? ? r ? : ? : -; ? ? ? * : ? : x;" if rst
                    else "0 r ? : ? : 0; 1 r ? : ? : 1; ? n ? : ? : -; * ? ? : ? : -; ? ? * : ? : x;")
            inputs = "d, c, r, n" if rst else "d, c, n"
            self.mods.append(f"primitive {prim}(q, {inputs}); output q; reg q; input {inputs}; table {rows} endtable endprimitive")
            state = f"reg NT; {prim} (Q, D, CK, {'RN, ' if rst else ''}NT);"
        else:
            late = " always @(NT) q <= 1'bx;" if r.random() < (.3 if self.exotic else .01) else ""
            state = (f"reg NT, q; buf (Q, q); always @(posedge CK{' or negedge RN' if rst else ''}) {'if (!RN) q <= 0; else ' if rst else ''}q <= D;{late}")
        self.mods.append(f"module {cell}({', '.join(ports)}, Q); input {', '.join(ports)}; output Q; {state}\n  specify {' '.join(spec)} endspecify\nendmodule")
        self.body.append(f"wire {q}; {cell} u{q}({d}, {ck}{', ' + rst if rst else ''}, {q});")
        self.notifiers.append(f"dut.u{q}.NT")
        return q

    def buffered(self, x, times, invert=False):
        for _ in range(times):
            y = self.net("b")
            if self.r.random() < .5:
                self.body.append(f"wire {y}; assign #{self.d(.01, .04)} {y} = {x};")
            else:
                cell = self.net("cell")
                self.mods.append(f"module {cell}(A, Y); input A; output Y; buf (Y, A); specify (A => Y) = ({self.d(.01, .04)}, {self.d(.01, .04)}); endspecify endmodule")
                self.body.append(f"wire {y}; {cell} u{y}({x}, {y});")
            x = y
        if invert:
            y = self.net("b")
            self.body.append(f"wire {y}; not #{self.d(.01, .04)} g{y}({y}, {x});")
            x = y
        return x

    def exotics(self, nets, clocks):
        """What must keep its events."""
        r = self.r
        w, v = r.choice(nets), r.choice(nets)
        pick = r.randrange(7)
        q = self.net("e")
        if pick == 0:                             # a clock gate that may be late
            self.body.append(f"wire {q}; and #{self.d()} g{q}({q}, {clocks[0]}, {w});")
            clocks.append(q)
        elif pick == 1:                           # a pulse, as long as a chain of cells
            late = self.buffered(clocks[0], r.randint(1, 3), True)
            self.body.append(f"wire {q}; and #{self.d(.005, .05)} g{q}({q}, {clocks[0]}, {late});")
            clocks.append(q)
        elif pick == 2:                           # a divided clock
            self.body.append(f"reg {q}; initial {q} = 0; always @(posedge {clocks[0]}) {q} <= #{self.d()} ~{q};")
            clocks.append(q)
        elif pick == 3:                           # a latch, its gate out of logic
            self.body.append(f"reg {q}; always @* if ({w}) {q} = {v};")
            nets.append(q)
        elif pick == 4:                           # an event control on a net that may have glitches
            self.body.append(f"reg [7:0] {q}; initial {q} = 0; always @(posedge {w}) {q} = {q} + 1;")
            nets.append(f"{q}[0]")
        elif pick == 5:                           # ... which triggers a named event
            self.body.append(f"event E{q}; reg [7:0] {q}; initial {q} = 0; always @({w}) -> E{q}; always @(E{q}) {q} = {q} + 1;")
            nets.append(f"{q}[1]")
        else:                                     # an asynchronous reset out of logic
            self.body.append(f"reg {q}; always @(posedge {clocks[0]} or negedge {w}) if (!{w}) {q} <= 0; else {q} <= {v};")
            nets.append(q)


def source(seed):
    return undelayed(seed) if seed % 8 == 7 else logic(seed) if seed % 8 == 3 else delayed(seed)


def delayed(seed):
    n = Netlist(seed)
    r = n.r
    same = r.random() < .5                        # inputs may change with the clock: then all of them have a delay
    ins = [f"i{k}" for k in range(r.randint(2, 5))]
    entry = [n.buffered(x, r.randint(1, 2)) if same or r.random() < .3 else x for x in ins]
    tree = [n.buffered("clk", r.randint(0, 2)) for _ in range(1 if n.clean else r.randint(1, 2))]
    resets = [n.buffered("rst_n", r.randint(0, 2))] if r.random() < .7 else []
    nets, clocks = list(entry), list(tree)
    regs = [n.net("r") for _ in range(r.randint(2, 5))]   # written at the end: feedback
    for x in regs:
        n.body.append(f"wire {x};")
    nets += regs
    for _ in range(r.randint(3, 25)):
        nets.append(n.gate(nets[-12:] if len(nets) > 12 and r.random() < .7 else nets))
        if n.exotic and r.random() < .12:
            n.exotics(nets, clocks)
        if r.random() < .25:
            nets.append(n.flop(r.choice(clocks), nets[-1], resets))
    for x in regs:
        n.body.append(f"assign {x} = {n.flop(r.choice(clocks), r.choice(nets[len(entry):]), resets)};")
    if r.random() < .5:                           # words beside the bits: a counter, an adder with a delay, a memory
        w = r.randint(3, 40)
        wait = f"#{n.d()} " if n.clean else ""
        bits = ", ".join(r.choice(nets) for _ in range(min(w, 3)))
        n.body.append(f"reg [{w - 1}:0] cnt; wire [{w - 1}:0] sum, got; reg [{w - 1}:0] mem [0:7]; integer j; initial for (j = 0; j < 8; j = j + 1) mem[j] = j * 5;\n"
                      f"  assign #{n.d()} sum = cnt + {{{bits}}}; assign {r.choice(['', f'#{n.d()} '])}got = mem[sum[2:0]];\n"
                      f"  always @(posedge {clocks[0]}{' or negedge ' + resets[0] if resets else ''}) {f'if (!{resets[0]}) cnt <= {wait}0; else ' if resets else ''}cnt <= {wait}sum ^ {{got, 1'b1}};\n"
                      f"  always @(posedge {clocks[0]}) if (cnt[1]) mem[cnt[2:0]] <= {wait}sum;")
        nets += ["^cnt", "^got", "sum[0]"]
        words = ", cnt, sum, got"
    else:
        words = ""
    outs = [x for x in nets if x not in ins][-24:]
    out = f"{{{', '.join(outs)}{words}}}"
    ow = 200
    ports = ["clk", "rst_n"] + ins
    quick = [x for x in n.quick] + (["cnt"] if words and not n.clean else [])
    s = "\n".join(n.mods) + f"\nmodule chip({', '.join(ports)}, o, f); input {', '.join(ports)}; output [{ow - 1}:0] o; output [63:0] f;\n  " + "\n  ".join(n.body) + f"\n  assign o = {out}, f = {{{', '.join(quick)}}};\nendmodule\n"

    # ---- the bench ----
    half = r.choice([1.2, 2.5, 5, 5, 12]) * r.uniform(.9, 1.1)
    turns = r.choice([30, 60, 90])
    def rnd():
        return f"{{{', '.join(ins)}}} = $random(seed);"
    look = f'$display("%0t %h%s", $time, o, "");'.replace("%s", "").replace(', ""', "")
    style = r.choice(["scan", "scan", "plain", "plain", "rare", "threads", "threads", "offset"])
    notes = f'$display("N %b", {{{", ".join(n.notifiers)}}});' if n.notifiers else ""
    s += f"`default_nettype wire\nmodule top;\n  reg clk{r.choice(['', ' = 0'])}, rst_n{r.choice(['', ' = 0', ' = 1'])}; reg {', '.join(ins)}; wire [{ow - 1}:0] o; wire [63:0] f; integer k, seed; real at;\n  chip dut({', '.join(ports)}, o, f);\n"
    s += f"  initial begin\n    seed = {seed + 1}; clk = 0; rst_n = {r.choice(['0', '0', '1'])}; {rnd()} at = 0;\n    #{half * 3:.6f} rst_n = 1; #{half:.6f};\n"
    h = f"{half:.6f}"
    change = rnd() if r.random() < .8 else f"if (k % 5 == 0) {rnd()}"
    if style == "scan":                           # one look a cycle, each time a little later
        step = half / turns
        s += (f"    for (k = 0; k < {turns}; k = k + 1) begin\n      {change if same else ''} clk = 1; #(at) {look} #({half * 1.001:.6f} - at) clk = 0; {change if not same else ''}\n"
              f"      #({'at' if r.random() < .5 else h}) {look if r.random() < .5 else ''} #{h}; {look}\n      at = at + {step:.6f};\n    end\n")
    elif style == "threads":
        s += f"    #{turns * 2 * half:.6f} {look} {notes} $finish;\n  end\n"
        s += f"  initial begin #{half * 5:.6f}; forever #{h} clk = ~clk; end\n"
        if same:
            s += f"  always @(posedge clk) {{{', '.join(ins)}}} <= $random(seed);\n"
        else:
            s += f"  always @(negedge clk) begin {rnd()} end\n"
        s += f"  always @({r.choice(['posedge', 'negedge'])} clk) {r.choice(['', f'#{r.uniform(0, half * .9):.6f} '])}{look}\n  always @(o) if (k === 99) k = 98;\n" if r.random() < .15 else \
             f"  always @({r.choice(['posedge', 'negedge'])} clk) {r.choice(['', f'#{r.uniform(0, half * .9):.6f} '])}{look}\n"
        # A look at the very edge has a race with logic without a delay behind the inputs (11.4.2): every other bench looks 1 fs later.
        at_edge = re.search(r"always @\((?:pos|neg)edge clk\) \$display", s)
        if at_edge and seed % 2:
            s = s.replace(at_edge[0], at_edge[0].replace("$display", "#0.000001 $display"))
        return "`timescale 1ns/1fs\n// prints\n" + ("// race\n" if at_edge and not seed % 2 else "") + s + "endmodule\n"
    elif style == "offset":                       # inputs a while after the clock, while its changes are on their way
        a, b = sorted([r.uniform(0, half * .9), r.uniform(0, half * 1.8)])
        s += f"    #{turns * 2 * half:.6f} {look} {notes} $finish;\n  end\n  initial begin #{half * 5:.6f}; forever #{h} clk = ~clk; end\n"
        s += f"  always @(posedge clk) begin #{a:.6f} {rnd()} $display(\"F %0t %h\", $time, f); #{b - a:.6f} $display(\"F %0t %h\", $time, f); {rnd() if r.random() < .3 else ''} end\n"
        if r.random() < .5:
            s += f"  always @({r.choice(['posedge', 'negedge'])} clk) if ($time > 0) $display(\"%h\", o);\n"
        return "`timescale 1ns/1fs\n// prints\n" + s + "endmodule\n"
    else:
        when = "" if style == "plain" else f"if (k % {r.choice([7, 11])} == 3) "
        early = f"{when}begin #{r.uniform(0, half):.6f} {look} end" if r.random() < .5 else f"{when}{look}"
        reset = f"if (k % 13 == {r.randint(5, 9)}) begin rst_n = 0; #{r.uniform(.01, half):.6f} rst_n = 1; #{h}; end" if r.random() < .5 else ""
        order = [change, "clk = 1;"] if r.random() < .5 else ["clk = 1;", change]
        if not same:
            order = ["clk = 1;"]
        s += (f"    for (k = 0; k < {turns}; k = k + 1) begin\n      {' '.join(order)} {early} #{h} clk = 0; {'' if same else change} #{h};\n"
              f"      {look if r.random() < .7 else ''} {reset}\n    end\n")
    s += f"    #{half * 9:.6f} {look} {notes} $finish;\n  end\nendmodule\n"
    return "`timescale 1ns/1fs\n" + s


def logic(seed):
    """Delayed logic alone, no register anywhere: some changes come when all has arrived, some long before."""
    n = Netlist(seed)
    r = n.r
    ins = [f"i{k}" for k in range(r.randint(2, 6))]
    nets = list(ins)
    for _ in range(r.randint(3, 25)):
        nets.append(n.gate(nets[-12:]))
    if r.random() < .8:                           # without module paths
        n.mods = [m.split("\n  specify")[0] + "\nendmodule" for m in n.mods]
    w = r.choice([4, 40, 90])
    n.body.append(f"wire [{w - 1}:0] y, z; assign #{n.d()} y = ~v ^ {{{', '.join(nets[-3:])}}}; assign #({n.d()}, {n.d()}) z = v & (y << 1);")
    outs = nets[len(ins):] + ["y", "z"]
    waits = [f"#{r.uniform(.5, 4):.6f}" for _ in range(3)] + [f"#{r.uniform(0, .4):.6f}" for _ in range(r.choice([0, 0, 1, 3]))]
    look = f"$display(\"%0t %b\", $time, {{{', '.join(outs)}}});"
    body = "\n    ".join(f"{r.choice([f'{x} = $random(seed);' for x in ins] + ['v = {v, v} ^ $random(seed);'])} {r.choice(waits)}; "
                         f"{look if r.random() < .6 else ''}" for _ in range(r.randint(3, 9)))
    strobe = r.choice(["", "", "", "  initial #20 $monitor(\"m %b\", y);\n", f"  always @(i0) $display(\"i0 %b\", {outs[0]});\n"])
    return ("`timescale 1ns/1fs\n" + "\n".join(n.mods) + f"\nmodule top;\n  reg {', '.join(ins)}; reg [{w - 1}:0] v; integer k, seed;\n  "
            + "\n  ".join(n.body) + f"\n{strobe}  initial begin\n    seed = {seed}; v = 0; {{{', '.join(ins)}}} = 0;\n"
            f"    for (k = 0; k < 40; k = k + 1) begin\n    {body}\n    end\n    #9 {look}\n  end\nendmodule\n")


UDPS = """primitive uff(q, d, c); output q; reg q; input d, c; table 0 r : ? : 0; 1 r : ? : 1; ? n : ? : -; * ? : ? : -; endtable endprimitive
primitive uffr(q, d, c, r); output q; reg q; input d, c, r; table 0 r 1 : ? : 0; 1 r 1 : ? : 1; ? n ? : ? : -; * ? ? : ? : -; ? ? 0 : ? : 0; ? ? r : ? : -; endtable endprimitive
module ff(D, CK, RN, Q); input D, CK, RN; output Q; uff (Q, D, CK); endmodule
module ffr(D, CK, RN, Q); input D, CK, RN; output Q; uffr (Q, D, CK, RN); endmodule
"""


def undelayed(seed):
    """Flip-flops from a library without delays, beside registers: dividers whose output is a clock, looks after `#0`.
    What the divided clock takes comes from registers written with `<=` alone, for nothing else is certain."""
    r = random.Random(seed)
    ins, body, wires = ["i0", "i1", "i2"], [], []
    def flops(clock, sources, count, tag, divides):
        """(registers, cells) of one clock; `divides`: some cell toggles, a clock for others."""
        regs = [f"{tag}r{k}" for k in range(r.randint(1, 4))]
        cells = [f"{tag}u{k}" for k in range(count)]
        def data(more):
            a, b = r.choices(sources + more, k=2)
            return r.choice([a, f"~{a}", f"{a} ^ {b}", f"{a} & {b}", f"({a} ? {b} : ~{b})"])
        for x in regs:
            body.append(f"reg {x}; always @(posedge {clock}{r.choice(['', ' or negedge rst_n'])}) {{}}")
            head = "if (!rst_n) " + f"{x} <= 0; else " if "negedge" in body[-1] else ""
            body[-1] = body[-1].replace("{}", f"{head}{x} <= {data(regs + cells)};")
        for k, x in enumerate(cells):
            wires.append(x)
            d = f"~{x}" if divides and k == 0 else data(regs + cells)
            body.append(f"wire {x}; {'ffr' if k == 0 or r.random() < .6 else 'ff'} u{x}({d}, {clock}, rst_n, {x});")
        return regs, cells
    regs, cells = flops("clk", ins, r.randint(1, 5), "a", True)
    nets = regs + cells
    if r.random() < .6:
        slow = r.choice([cells[0], "gated"])
        if slow == "gated":
            body.append(f"wire gated; assign gated = {cells[0]} & ~i0;" if r.random() < .3 else f"wire gated; buf (gated, {cells[0]});")
        more, others = flops(slow, regs, r.randint(0, 3), "b", False)
        nets += more + others
    look = f"$display(\"%0t %b\", $time, {{{', '.join(nets)}}});"
    names = "".join(f"wire {x}; " for x in wires)
    text = "\n  ".join(b.replace(f"wire {x}; ", "", 1) if (x := b.split(";")[0][5:]) in wires else b for b in body)
    wait = r.choice(["", "#0", "#0", "#1", "#(at)", "#(one)"])
    return (f"{UDPS}module top;\n  reg clk, rst_n, i0, i1, i2; integer k, seed; real at; real one = 1;\n  {names}\n  {text}\n"
            f"  initial begin\n    seed = {seed}; at = 0; clk = 0; rst_n = 0; {{i0, i1, i2}} = 0; #3 rst_n = 1;\n"
            f"    for (k = 0; k < 60; k = k + 1) begin\n      #2 {{i0, i1, i2}} = $random(seed); #3 clk = 1; {wait} {look if wait else ''} #5 clk = 0;\n"
            f"      {look} if (k == 30) begin #1 rst_n = 0; {r.choice(['', '#0 ' + look])} #1 rst_n = 1; end\n    end\n  end\nendmodule\n")


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
