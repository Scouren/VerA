#!/usr/bin/env python3
"""Random clocked designs with buses that several drivers share, and with latches (tools/digital_fuzz.py --kind buses).

    tools/digital_buses.py SEED

Drivers: `en ? d : 'bz` (whole or in ranges, nested), bufif1/bufif0/notif1/notif0, in the module itself, behind output and
inout ports, one enable at a time from a decoder, or any (two that disagree give x, none gives z), unknown before the first
reset. Readers: registers, logic, `=== 1'bz`, casez, another bus. Latches: `always @*` and `@(g or d)` without an else, open while the
clock is high, low, or by a registered enable; chains of both phases. Where an enable goes away in the time step in which the data
change, or a latch opens at the edge at which a register reads it,
11.4.2 leaves the value open (`// race`: the event queue may then differ from the static schedule); nothing else races.
In a fifth of the designs the bench forces registers, latches, buses and parts of buses, to constants or to what follows `s`, and
releases them, all or a part, for good or many times over: 1 time unit after an edge, so that this does not race either.
"""
import random
import sys


class Design:
    def __init__(self, seed, latches=None):
        self.r = random.Random(seed * 6151 + 5)
        self.latches = self.r.random() < 0.6 if latches is None else latches
        self.n = 0
        self.race = False
        self.f = random.Random(seed * 7919 + 11)   # of its own: the design of a seed is the same with and without the forces
        self.forces = self.f.random() < 0.2   # (such a design has no static schedule: Plan, dig/plan.cpp)
        self.held = []

    def force(self, instances):
        """A statement of the bench that forces something, or releases what is forced."""
        f = self.f
        if self.held and f.random() < 0.6:
            to, w, net = self.held.pop(f.randrange(len(self.held)))
            if net and w > 1 and f.random() < 0.4:   # the bits beside stay forced
                hi = f.randrange(w)
                lo = f.randrange(hi + 1)
                self.held.append((to, w, net))
                return f"release {to}[{hi}:{lo}];"
            return f"release {to};"
        n, w, net = f.choice(self.targets)
        to = f"u{f.randrange(instances)}.{n}"
        self.held.append((to, w, net))
        at, wide = "", w
        if net and w > 1 and f.random() < 0.4:
            hi = f.randrange(w)
            lo = f.randrange(hi + 1)
            at, wide = f"[{hi}:{lo}]", hi - lo + 1
        return f"force {to}{at} = {f.choice([str(wide) + chr(39) + 'h' + format(f.getrandbits(wide), 'x'), f's ^ 32{chr(39)}h{f.getrandbits(32):x}', str(wide) + chr(39) + 'bz' if net else 's'])};"

    def name(self, k):
        self.n += 1
        return f"{k}{self.n}"

    def value(self, sc, w):
        """An expression of w bits (sc: name, width)."""
        r = self.r

        def leaf():
            if r.random() < 0.1:
                return f"{w}'h{r.getrandbits(w):x}"
            n, v = r.choice(sc)
            if v > 1 and r.random() < 0.3:
                hi = r.randrange(v)
                lo = r.randrange(hi + 1)
                return f"{n}[{hi}:{lo}]"
            return n
        k = r.random()
        if k < 0.3:
            return leaf()
        if k < 0.75:
            return f"({leaf()} {r.choice(['+', '^', '&', '|', '-', '^'])} {leaf()})"
        if k < 0.9:
            return f"({self.bit(sc)} ? {leaf()} : {leaf()})"
        return f"{{{leaf()}, {leaf()}}}"

    def bit(self, sc):
        r = self.r
        n, v = r.choice(sc)
        k = r.random()
        if k < 0.6:
            return f"{n}[{r.randrange(v)}]" if v > 1 else n
        if k < 0.75:
            return f"(^{n})"
        if k < 0.9:
            return f"({n} == {v}'d{r.randrange(1 << min(v, 3))})"
        return f"(|{n})"

    def drive(self, bus, w, en, sc, subs):
        """One driver of `bus`."""
        r = self.r
        lo, wide = 0, w
        if w > 2 and r.random() < 0.25:
            wide = r.randrange(1, w)
            lo = r.randrange(w - wide + 1)
        to = bus if wide == w and r.random() < 0.7 else f"{bus}[{lo + wide - 1}:{lo}]"
        d = self.value(sc, wide)
        z = r.choice([f"{wide}'bz", f"{{{wide}{{1'bz}}}}", "'bz"])
        k = r.random()
        if k < 0.4:
            return f"  assign {to} = {en} ? {d} : {z};\n" if r.random() < 0.7 else f"  assign {to} = !{en} ? {z} : {d};\n"
        if k < 0.5:
            other = self.bit(sc)
            return f"  assign {to} = {en} ? ({other} ? {d} : {z}) : {z};\n"
        if k < 0.7:
            n = self.name("dv")
            gate = r.choice(["bufif1", "bufif1", "notif1", "bufif0", "notif0"])
            e = en if gate.endswith("1") else f"~{en}"
            s = f"  wire [{wide - 1}:0] {n}; assign {n} = {d};\n"
            if wide == 1:
                return s + f"  {gate} ({to}, {n}, {e});\n"
            if r.random() < 0.5:
                return s + f"  {gate} {self.name('g')} [{wide - 1}:0] ({to}, {n}, {e});\n"
            i = self.name("gi")
            return s + f"  genvar {i}; generate for ({i} = 0; {i} < {wide}; {i} = {i} + 1) begin : {self.name('gb')}\n    {gate} g({bus}[{lo} + {i}], {n}[{i}], {e});\n  end endgenerate\n"
        kind = r.choice(["drv_out", "drv_io", "drv_reg"])
        subs.add(kind)
        clock = ".clk(clk), " if kind == "drv_reg" else ""
        n = self.name("dv")
        return f"  wire [{wide - 1}:0] {n}; assign {n} = {d};\n  {kind} #({wide}) {self.name('u')}({clock}.en({en}), .d({n}), .b({to}));\n"

    def source(self):
        r = self.r
        s = ""
        subs = set()
        regs = [(self.name("r"), r.choice([1, 2, 4, 8, 8, 16, 32])) for _ in range(r.randrange(2, 6))]
        base = [("s", 32), ("cnt", 5)] + regs
        body = "".join(f"  reg [{w - 1}:0] {n};\n" for n, w in regs)
        seen, buses = list(base), []
        for _ in range(r.randrange(0 if self.latches else 1, 4)):
            b, w = self.name("bus"), r.choice([1, 1, 4, 8, 8, 32, 70])
            many = r.choice([1, 2, 3, 4, 8])
            body += f"  {r.choice(['wire', 'tri', 'wire'])} [{w - 1}:0] {b};\n"
            how = r.random()
            if how < 0.7:   # one at a time, or none
                en = self.name("en")
                bits = max(1, many.bit_length())
                body += f"  reg [{many - 1}:0] {en};\n  always @(posedge clk) if (rst) {en} <= 0; else {en} <= 1 << {r.choice(seen[:2])[0]}[{bits - 1}:0];\n"
                ens = [f"{en}[{i}]" for i in range(many)]
            else:
                ens = [self.bit(seen) for _ in range(many)]
            sc = seen if r.random() < 0.5 else base
            for i in range(many):
                body += self.drive(b, w, ens[i], sc, subs)
            buses.append((b, w))
            seen.append((b, w))
            if r.random() < 0.5:
                n = self.name("is")
                body += f"  wire {n}; assign {n} = {r.choice([f'{b} === {w}{chr(39)}bz', f'{b}[0] === 1{chr(39)}bz', f'(^{b}) === 1{chr(39)}bx', f'{b} !== {{{w}{{1{chr(39)}bz}}}}'])};\n"
                seen.append((n, 1))
        if self.latches:
            for _ in range(r.randrange(1, 5)):
                n, w = self.name("l"), r.choice([1, 4, 8, 32])
                phase = r.choice(["clk", "~clk", "en"])
                # An open latch follows what changes with the other edge, or that settles before: registers and older latches, never a bus with a loop through it.
                src = base + [x for x in seen if x[0].startswith("l")]
                d = self.value(src, w)
                g = phase
                if phase == "en":
                    g, self.race = self.bit(base), True
                elif r.random() < 0.4:
                    g = f"({phase} && {self.bit(base)})"
                    self.race = self.race or phase == "clk"
                self.race = self.race or phase == "clk"   # a register may read it at the edge that opens it
                g1 = self.name("lg")
                body += f"  wire {g1}; assign {g1} = {g};\n  reg [{w - 1}:0] {n};\n"
                k = r.random()
                dn = self.name("ld")
                body += f"  wire [{w - 1}:0] {dn}; assign {dn} = {d};\n"
                if k < 0.4:
                    body += f"  always @* if ({g1}) {n} = {dn};\n"
                elif k < 0.7:
                    body += f"  always @({g1} or {dn}) begin if ({g1}) {n} = {dn}; end\n"
                elif k < 0.85 and w > 1:
                    self.race = True
                    body += f"  always @* begin if ({g1}) {n}[{w - 1}:1] = {dn}[{w - 1}:1]; if ({self.bit(base)}) {n}[0] = {dn}[0]; end\n"
                else:
                    body += f"  always @* if (rst) {n} = 0; else if ({g1}) {n} = {dn};\n"
                seen.append((n, w))
        for n, w in regs:
            v = self.value(seen, w)
            c = r.random()
            text = f"{n} <= {v};" if c < 0.6 else f"if ({self.bit(seen)}) {n} <= {v};" if c < 0.8 else f"casez ({r.choice(seen)[0]}) 4'b1???: {n} <= {v}; 4'bz0?1: {n} <= {n} + 1; default: {n} <= {self.value(seen, w)}; endcase"
            reset = f"if (rst) {n} <= {r.getrandbits(w)}; else " if r.random() < 0.9 else ""
            body += f"  always @(posedge clk) {reset}{text}\n"
        self.targets = [(n, w, n.startswith("bus")) for n, w in seen[1:] if not n.startswith("is")]
        q = " ^ ".join(n if w <= 32 else f"({n} ^ ({n} >> 32))" for n, w in seen[2:])
        cells = {
            "drv_out": "module drv_out #(parameter W = 1)(input en, input [W-1:0] d, output [W-1:0] b);\n  assign b = en ? d : {W{1'bz}};\nendmodule\n",
            "drv_io": "module drv_io #(parameter W = 1)(input en, input [W-1:0] d, inout [W-1:0] b);\n  assign b = en ? d : {W{1'bz}};\nendmodule\n",
            "drv_reg": "module drv_reg #(parameter W = 1)(input clk, input en, input [W-1:0] d, inout [W-1:0] b);\n  reg [W-1:0] m;\n  always @(posedge clk) if (!en) m <= b; else m <= m + 1;\n"
                       "  assign b = en ? d ^ m : {W{1'bz}};\nendmodule\n"}
        s += "".join(cells[k] for k in sorted(subs))
        s += "module dut(input clk, input rst, input [31:0] s, output [31:0] q);\n  reg [4:0] cnt;\n  always @(posedge clk) if (rst) cnt <= 0; else cnt <= cnt + 1;\n" + body + f"  assign q = {q};\nendmodule\n"
        many = r.choice([1, 1, 2, 4])
        s += "module top;\n  reg clk, rst; reg [31:0] s, sum; integer i;\n"
        s += "".join(f"  wire [31:0] q{i}; dut u{i}(.clk(clk), .rst(rst), .s(s{f' ^ {i * 40503}' if i else ''}), .q(q{i}));\n" for i in range(many))
        every = "$display(\"%0t " + " %b" * many + "\", $time" + "".join(f", q{i}" for i in range(many)) + ");"
        s += "  always @(posedge clk) if (rst) s <= 32'h%x; else s <= {s[30:0], s[31] ^ s[21] ^ s[1] ^ s[0]};\n" % (r.getrandbits(32) | 1)
        s += "  initial begin\n    clk = 0; rst = 1; sum = 0;\n    repeat (3) begin #5 clk = 1; #5 clk = 0; end\n    #1 rst = 0; #1 " + every + "\n"
        for _ in range(r.randrange(1, 4)):
            look = r.choice([every, "", "sum = {sum[30:0], sum[31]} ^ q0;", f"if (i % 5 == 2) {every}"])
            if self.forces:
                s += "    " + " ".join(self.force(many) for _ in range(self.f.randrange(1, 4))) + "\n"
            inside = f"if (i % {self.f.choice([3, 10])} == 1) begin #1 {self.force(many)} {self.force(many)} end " if self.forces and self.f.random() < 0.5 else ""
            s += f"    for (i = 0; i < {r.choice([7, 40, 150])}; i = i + 1) begin {inside}#5 clk = 1; {'#1 ' + every if r.random() < 0.2 else ''} #5 clk = 0; {look and '#1 ' + look} end\n    #1 {every} $display(\"%h\", sum);\n"
        return s + "    $finish;\n  end\n" + ("  // race: a latch closes when its data change\n" if self.race else "") + "endmodule\n"


def source(seed):
    return Design(seed).source()


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
