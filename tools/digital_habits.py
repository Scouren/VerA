#!/usr/bin/env python3
"""Random clocked designs with the habits of hand-written RTL (tools/digital_fuzz.py --kind habits).

    tools/digital_habits.py SEED

What sends a process, or a whole design, to the event queue when a compiler does not expect it: system tasks in
clocked blocks ($display, $write, $strobe, $fdisplay, $finish, under conditions seldom, often or always true, in loops and tasks);
modules nobody connects, inputs tied to constants, logic whose inputs change late or never; `=` to elements of arrays in clocked
and combinational blocks, with constant indices, loop variables and variables; part selects by a loop variable; `while`
loops; fifos, arbiters, memories of single bits. Nothing races: what differs between two orders of
11.4.2 is the order of lines printed in one time step alone (`// prints`: compared sorted with the event queue's).
"""
import random
import sys


class Design:
    def __init__(self, seed):
        self.r = random.Random(seed * 7919 + 13)
        self.finishes = False
        self.n = 0

    def name(self, k):
        self.n += 1
        return f"{k}{self.n}"

    def const(self, w):
        r = self.r
        v = r.getrandbits(w) if r.random() < 0.6 else r.choice([0, 1, (1 << w) - 1])
        return f"{w}'h{v:x}"

    # ---- expressions. scope: (name, width, count, low index); count 0: no array ----
    def index(self, sc, count, low):
        """An index that is mostly inside."""
        r = self.r
        k = r.random()
        if k < 0.35:
            return str(low + r.randrange(count))
        bits = max(1, (count - 1).bit_length())
        n = [x for x in sc if not x[2] and x[1] >= bits]
        if not n:
            return str(low + r.randrange(count))
        v = r.choice(n)
        part = v[0] if v[1] == bits else f"{v[0]}[{bits - 1}:0]"
        if (1 << bits) != count and r.random() < 0.7:
            part = f"({part} % {count})"
        return f"{low} + {part}" if low else part

    def leaf(self, sc):
        r = self.r
        if r.random() < 0.12:
            return self.const(r.choice([1, 4, 8, 16, 32]))
        n, w, count, low = r.choice(sc)
        if count:
            n = f"{n}[{self.index(sc, count, low)}]"
            return n
        k = r.random()
        if w > 1 and k < 0.2:
            return f"{n}[{r.randrange(w)}]"
        if w > 1 and k < 0.3:
            return f"{n}[{self.index(sc, w, 0)}]"
        if w >= 8 and k < 0.4:
            lo = r.randrange(w - 4)
            return f"{n}[{lo} +: {r.randrange(1, 5)}]"
        return n

    def expr(self, sc, d):
        r = self.r
        if d <= 0 or r.random() < 0.15:
            return self.leaf(sc)
        e = lambda: self.expr(sc, d - 1)
        k = r.random()
        if k < 0.55:
            return f"({e()} {r.choice(['+', '-', '^', '&', '|', '+', '^', '*'])} {e()})"
        if k < 0.7:
            return f"({e()} {r.choice(['<', '>=', '==', '!=', '&&', '||'])} {e()})"
        if k < 0.78:
            return f"({r.choice(['~', '!', '^', '|', '&'])}{e()})"
        if k < 0.88:
            return f"({e()} ? {e()} : {e()})"
        if k < 0.94:
            return f"({e()} {r.choice(['<<', '>>'])} {r.randrange(1, 9)})"
        return f"{{{self.leaf(sc)}, {self.leaf(sc)}}}"

    def cond(self, sc):
        """A condition: true often, seldom, or as it comes."""
        r = self.r
        k = r.random()
        if k < 0.3:
            return f"s[{r.randrange(24)} +: {r.randrange(2, 7)}] == {r.randrange(4)}"
        return self.expr(sc, r.choice([1, 2]))

    # ---- statements ----
    def say(self, sc, ind):
        r = self.r
        args = [self.expr(sc, r.choice([0, 0, 1, 2])) for _ in range(r.randrange(0, 4))]
        fmt = " ".join(["%0t %m"] + [r.choice(["%h", "%d", "%0d", "%b", "%0h", "%o"]) for _ in args])
        text = ", ".join([f'"{fmt}"', r.choice(["$time", "$time", "$stime", "$realtime"])] + args)
        k = r.random()
        if k < 0.7:
            return f"{ind}$display({text});\n"
        if k < 0.78:
            return f'{ind}begin $write({text}); $write("%h\\n", {self.leaf(sc)}); end\n'
        if k < 0.88:
            regs = [x[0] for x in self.regs if not x[2]] or ["cfg"]
            return f'{ind}$strobe("%0t %m strobe %h", $time, {r.choice(regs)});\n'
        return f"{ind}$fdisplay(1, {text});\n"

    def target(self, sc, t):
        r = self.r
        n, w, count, low = t
        if count:
            n = f"{n}[{self.index(sc, count, low)}]"
            if r.random() < 0.8 or w == 1:
                return n
        elif w == 1 or r.random() < 0.75:
            return n
        k = r.random()
        if k < 0.4:
            return f"{n}[{r.randrange(w)}]"
        if k < 0.7:
            return f"{n}[{self.index(sc, w, 0)}]"
        lo = r.randrange(w)
        return f"{n}[{lo} +: {r.randrange(1, w - lo + 1)}]"

    def stmt(self, sc, regs, locals_, d, ind):
        r = self.r
        k = r.random()
        if d > 0 and k < 0.22:
            s = f"{ind}if ({self.cond(sc)}) begin\n{self.stmts(sc, regs, locals_, d - 1, ind + '  ')}{ind}end\n"
            if r.random() < 0.5:
                s += f"{ind}else begin\n{self.stmts(sc, regs, locals_, d - 1, ind + '  ')}{ind}end\n"
            return s
        if d > 0 and k < 0.3:
            v = r.choice([x for x in sc if not x[2] and x[1] >= 3] or [("s", 64, 0, 0)])
            s = f"{ind}{r.choice(['case', 'casez'])} ({v[0]}[2:0])\n"
            for i in r.sample(range(8), r.randrange(2, 6)):
                s += f"{ind}3'd{i}: begin\n{self.stmts(sc, regs, locals_, d - 1, ind + '  ')}{ind}end\n"
            if r.random() < 0.7:
                s += f"{ind}default: begin\n{self.stmts(sc, regs, locals_, d - 1, ind + '  ')}{ind}end\n"
            return s + f"{ind}endcase\n"
        if d > 0 and k < 0.42 and self.loopvars:
            i = self.loopvars.pop()
            n = r.randrange(2, 7)
            inner = sc + [(i, 32, 0, 0)]
            down = r.random() < 0.3
            head = f"for ({i} = {n - 1}; {i} >= 0; {i} = {i} - 1)" if down else f"for ({i} = 0; {i} < {n}; {i} = {i} + 1)"
            s = f"{ind}{head} begin\n"
            for t in r.sample(regs + locals_, min(len(regs + locals_), r.randrange(1, 3))):
                op = "=" if t in locals_ else "<="
                if t[2]:
                    at = f"{t[0]}[{t[3]} + {i}]" if t[2] >= n else f"{t[0]}[{t[3]} + {i} % {t[2]}]"
                    s += f"{ind}  {at} {op} {self.expr(inner, 2)};\n"
                elif t[1] >= n:
                    w = t[1] // n
                    s += f"{ind}  {t[0]}[{i} * {w} +: {w}] {op} {self.expr(inner, 1)};\n" if r.random() < 0.6 else f"{ind}  {t[0]}[{i}] {op} {self.expr(inner, 1)};\n"
            s += self.stmts(inner, regs, locals_, d - 1, ind + "  ") if r.random() < 0.5 else ""
            self.loopvars.append(i)
            return s + f"{ind}end\n"
        if d > 0 and k < 0.5 and locals_ and self.whiles and self.loopvars:
            i = self.loopvars.pop()
            v = r.choice([x for x in locals_ if not x[2]] or [None])
            s = ""
            if v:
                n = r.randrange(2, 12)
                s = f"{ind}{i} = 0;\n{ind}while ({v[0]} != 0 && {i} < {n}) begin\n{ind}  {v[0]} = {r.choice([v[0] + ' >> 1', v[0] + ' & (' + v[0] + ' - 1)', v[0] + ' - 1'])};\n"
                s += self.stmts([x for x in sc if x[0] != i] + [(i, 32, 0, 0)], [], [x for x in locals_ if x != v] or locals_, 0, ind + "  ")
                s += f"{ind}  {i} = {i} + 1;\n{ind}end\n"
            self.loopvars.append(i)
            if s:
                return s
        if self.says and k > 0.88:
            return self.say(sc, ind)
        if locals_ and (not regs or r.random() < 0.55):
            return f"{ind}{self.target(sc, r.choice(locals_))} = {self.expr(sc, r.randrange(1, 4))};\n"
        return f"{ind}{self.target(sc, r.choice(regs))} <= {self.expr(sc, r.randrange(1, 4))};\n"

    def stmts(self, sc, regs, locals_, d, ind):
        return "".join(self.stmt(sc, regs, locals_, d, ind) for _ in range(self.r.randrange(1, 4)))

    def declare(self, k, arrays):
        r = self.r
        w = r.choice([1, 1, 2, 4, 5, 8, 8, 16, 32, 40, 64, 72, 100] if not arrays else [1, 1, 1, 4, 8, 8, 16, 32, 33])
        count = r.choice([2, 3, 4, 4, 5, 8, 8, 9, 16]) if arrays else 0
        low = r.choice([0, 0, 0, 1]) if count else 0
        n = self.name(k)
        up = r.random() < 0.7
        rng = f" [{low}:{low + count - 1}]" if up else f" [{low + count - 1}:{low}]"
        return (n, w, count, low), f"  reg [{w - 1}:0] {n}{rng if count else ''};\n"

    def clear(self, t, op, ind):
        n, w, count, low = t
        if not count:
            return f"{ind}{n} {op} {self.const(w)};\n"
        i = self.loopvars[-1]
        return f"{ind}for ({i} = 0; {i} < {count}; {i} = {i} + 1) {n}[{low} + {i}] {op} {self.const(w)};\n"

    def cell(self):
        r = self.r
        s, body = "module cell_t #(parameter ME = 0) (input clk, input rst, input [63:0] s, input [7:0] cfg, input tie, output [31:0] q);\n", ""
        ins = [("s", 64, 0, 0), ("s", 64, 0, 0), ("cfg", 8, 0, 0)]
        self.regs, blocks = [], []
        for _ in range(r.randrange(1, 4)):
            mine = []
            for _ in range(r.randrange(1, 4)):
                t, text = self.declare("r", r.random() < 0.35)
                mine.append(t)
                s += text
            self.regs += mine
            blocks.append(mine)
        seen = ins + self.regs
        shown = []
        for _ in range(r.randrange(0, 4)):   # logic
            loop = [self.name("i"), self.name("i")]
            self.loopvars, self.whiles, self.says = loop, r.random() < 0.15, r.random() < 0.05
            own = []
            for _ in range(r.randrange(1, 3)):
                t, text = self.declare("c", r.random() < 0.4)
                own.append(t)
                s += text
            s += f"  integer {loop[0]}, {loop[1]};\n"
            kept = [t for t in own if r.random() >= 0.97]   # (what it leaves as it was hangs on how often it is evaluated)
            self.finishes = self.finishes or bool(kept)
            text = "".join(self.clear(t, "=", "    ") for t in own if t not in kept)
            text += self.stmts(seen + own, [], own, 2, "    ")
            self.finishes = self.finishes or self.says   # (it prints as often as it is evaluated)
            body += f"  always @* begin\n{text}  end\n"
            seen = seen + own
            shown += own
        for _ in range(r.randrange(0, 3)):
            n, w = self.name("w"), r.choice([1, 4, 8, 16, 32, 40])
            s += f"  wire [{w - 1}:0] {n};\n"
            body += f"  assign {n} = {self.expr(seen, 3)};\n"
            seen = seen + [(n, w, 0, 0)]
            shown.append((n, w, 0, 0))
        if r.random() < 0.5:   # logic that hangs on what seldom or never moves
            n = self.name("k")
            s += f"  reg [7:0] {n};\n"
            body += f"  always @({r.choice(['tie', 'cfg', 'tie or cfg'])}) {n} = {r.choice(['cfg + 1', 'tie ? 8 : cfg', '8 - cfg'])};\n"
            if r.random() < 0.7:
                seen = seen + [(n, 8, 0, 0)]
        for mine in blocks:
            loop = [self.name("i"), self.name("i")]
            self.loopvars, self.whiles, self.says = loop, r.random() < 0.4, r.random() < 0.5
            locals_ = []
            for _ in range(r.randrange(0, 3)):
                t, text = self.declare("v", r.random() < 0.5)
                locals_.append(t)
                s += text
            s += f"  integer {loop[0]}, {loop[1]};\n"
            first = "".join(self.clear(t, "=", "      ") for t in locals_ if r.random() < 0.75)
            reset = "".join(self.clear(t, "<=", "      ") for t in mine if r.random() < 0.93) + "".join(self.clear(t, "=", "      ") for t in locals_)
            more = self.stmts(seen + locals_, mine, locals_, 2, "      ")
            more += "".join(self.stmt(seen + locals_, [t], locals_, 0, "      ") for t in mine if r.random() < 0.6)
            if self.says and r.random() < 0.3:
                more += f"      if ({r.choice(['1', 's[3:0] == ME', 's[9:0] == 77'])}) begin\n{self.say(seen + locals_, '        ')}      end\n"
            if r.random() < 0.06:
                self.finishes = True
                more += f"      if ({r.choice(['s[7:0] == 8', 's[9:0] == 5'])}) begin {self.say(seen + locals_, '').strip()} {r.choice(['$finish', '$finish(0)', '$stop'])}; end\n"
            edge = r.choice(["posedge clk"] * 4 + ["posedge clk or posedge rst"])
            body += f"  always @({edge}) if (rst) begin\n{reset or '      ;'}  end else begin\n{first}{more}  end\n"
        out = []
        for n, w, count, low in self.regs + shown:
            if count:
                out.append("{" + ", ".join(f"{n}[{low + i}]" for i in range(count)) + "}" if count * w <= 64 else f"{n}[{low + r.randrange(count)}]")
            else:
                out.append(f"{n} ^ ({n} >> 32)" if w > 32 else n)
        return s + body + "  assign q = " + " ^ ".join(f"({x})" for x in out) + ";\nendmodule\n"

    def source(self):
        r = self.r
        n = r.choice([1, 1, 2, 3, 5, 9])
        cell = self.cell()
        unused = r.random() < 0.4
        s = cell
        if unused:
            s += "module unused(input [7:0] a, input ck, output reg [7:0] y, output reg [3:0] z);\n  always @* case (a[1:0]) 0: y = a + 1; 1: y = a - 1; default: y = 0; endcase\n  always @(posedge ck) begin z <= z + 1; $display(\"never\"); end\nendmodule\n"
        s += "module top;\n  reg clk, rst; reg [63:0] s; reg [7:0] cfg; reg [31:0] sum; integer i, k;\n"
        tie = r.choice(["1'b0", "1'b1", "", "cfg[0]"])
        s += f"  wire [31:0] q [0:{n - 1}];\n  genvar g;\n  generate for (g = 0; g < {n}; g = g + 1) begin : u\n    cell_t #({r.choice(['g', 'g * 3', '1'])}) c(.clk(clk), .rst(rst), .s(s ^ (s << g)), .cfg({r.choice(['cfg', 'cfg', chr(56) + chr(39) + 'd5', ''])}), .tie({tie}), .q(q[g]));\n  end endgenerate\n"
        if unused:
            s += f"  wire [7:0] uy; unused uu(.a({r.choice(['', chr(56) + chr(39) + 'd3', 'cfg'])}), .ck({r.choice(['', '1' + chr(39) + 'b0'])}), .y(uy), .z());\n"
        s += "  always @(posedge clk) if (rst) s <= 64'h%x; else s <= {s[62:0], s[63] ^ s[62] ^ s[60] ^ s[59]};\n" % (r.getrandbits(64) | 1)
        s += "  task show; begin sum = 0; for (k = 0; k < %d; k = k + 1) sum = {sum[30:0], sum[31]} ^ q[k]; $display(\"%%0t %%h %%h\", $time, sum, q[%d]%s); end endtask\n" % (n, r.randrange(n), "")
        s += "  initial begin\n    clk = 0; rst = 1;%s\n    repeat (3) begin #5 clk = 1; #5 clk = 0; end\n    #1 rst = 0; #1 show;\n" % (" cfg = 8'd%d;" % r.randrange(8) if r.random() < 0.6 else "")
        for _ in range(r.randrange(1, 5)):
            k = r.random()
            times = r.choice([3, 10, 40, 120, 300])
            look = r.choice(["", "", "show;", "sum = {sum[30:0], sum[31]} ^ q[i %% %d];" % n, "if (i % 7 == 3) show;"])
            s += f"    for (i = 0; i < {times}; i = i + 1) begin #5 clk = 1; #5 clk = 0; {look} end\n    #1 $display(\"%h\", sum); show;\n"
            if k < 0.4:
                s += f"    #1 cfg = 8'd{r.randrange(8)}; #1 show;\n"
            elif k < 0.5:
                s += "    #1 rst = 1; #1 show; repeat (2) begin #5 clk = 1; #5 clk = 0; end #1 rst = 0; #1;\n"
        s += "    $finish;\n  end\n"
        s += "  // race: a block ends the run while others of the same edge print, or logic prints or keeps a value\n" if self.finishes else "  // prints\n"
        return s + "endmodule\n"


def source(seed):
    return Design(seed).source()


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
