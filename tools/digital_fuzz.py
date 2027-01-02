#!/usr/bin/env python3
"""Random clocked designs: the compiled program must print what `vera --run` prints.

    tools/digital_fuzz.py --vera build/vera [--seeds 1..100] [--keep DIR] [-j N]

The program runs most of such a design through the kernels of src/backend/digital_cycle.cpp
(two-state, instances as vector lanes, many cycles at a time); `--run` walks the same plan
statement by statement in four-state arithmetic. The designs aim at where the two could part:
x and z from memories, selects out of range and divisions; registers without a reset;
parts of vectors written by several blocks; loops, `casez`, signed arithmetic; test benches
that look every cycle, sometimes or only at the end, and that write into the design.
The compiler checks its own tables on the way (--verify-each).
Every design also runs without the static schedule (VERA_DIG_PLAN=0: the event queue alone).

--kind blocks takes them from tools/digital_rtl.py: different blocks side by side, memories, wide buses, clocks
that the design divides itself.

--kind benches: small designs under benches of several processes (tools/digital_benches.py), full of races that
the program must take in the order of --run; components enter and leave their kernels within a time step.

--kind functions: functions, tasks and loops, nets driven in parts (tools/digital_functions.py).

--kind habits: what hand-written RTL has beside clocked logic: system tasks, unused modules, `=` to arrays, `while` (tools/digital_habits.py).
--kind buses: nets with several drivers that let go of them (`en ? d : 'bz`, bufif1), and latches (tools/digital_buses.py).

--kind constructs: one of each construct that once sent a design to the event queue, forces and value change dumps that begin
and end anywhere, dumps compared too (tools/digital_constructs.py).
--kind lists: logic that keeps its value until what it names changes: written once, or seldom (tools/digital_lists.py).
--kind moments: all of it side by side, without a race: the event queue alone must print the same (tools/digital_moments.py).

--kind delays: `assign #d`, module paths and timing checks, under benches that look at any time (tools/digital_delays.py).
--kind events: netlists that the event queue runs, printed in the order in which they wake who waits (tools/digital_events.py).
--kind instances: instances that differ in one constant of a kind (tools/digital_instances.py).
--kind saves: one of each thing that a run keeps beside its variables (tools/digital_saves.py), for --save.
--kind meshes: instances that are wired to their neighbours (tools/digital_meshes.py).

VERA_DIG_FLOW (when compiling) says which kernels are tried: 0 lanes alone, 2 none of them (every component
a program of its own, src/backend/digital_flow.cpp), 3 such programs with their four-state version alone,
4 cut into parts however small, 6 cut along the instances, with one function for equal ones
(src/backend/digital_flow_twins.cpp).

The other kinds are designs that tools/verilog_model.py judges from the standard's rules alone:
exprs   expressions and statements in every size, sign and x/z context, at run time and in constants
clocks  several clocks, gated and derived ones, asynchronous resets, memories, wide values, writes
        from outside in mid-cycle: without a race, so the transcript is known
races   blocks and a bench that write with `=` what others read at the same edge: every printed state
        must be one that some order of 11.4.2 gives
formats every task that prints, with random formats and values (tools/digital_formats.py)

--vpi runs the designs with a VPI application (tests/vpi/inputs/observe.c) that hashes every object now and then
and is told of value changes and statements: a program compiled for applications against --run.
--save puts a $save somewhere into the run of every design: between two events, at a clock edge, in a fork, in an automatic
task. `--run`, the event queue alone and the program each save and go on; then `--run` and the program start again from
the state of each, and what they print and dump from there on must be what the uninterrupted run did. With --holds variables and
nets of the design are forced or assigned for a while, for a program has to know more of them than `--run` does (9.3).
Exit status 1 and the seeds when a design differs.

To compare two versions, build each whole from its commit (`nix build "git+file://$PWD?rev=HASH" --out-link DIR`). A `vera`
binary that was copied out of a build directory links its programs with the run-time library that is there now, so both sides
would run the new kernel (src/backend/link.cpp; VERA_RUNTIME_DIR says another directory).
"""
import argparse, concurrent.futures, os, random, re, shutil, subprocess, sys, tempfile, time


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.seed = seed
        self.up = set()    # vectors declared [0:n]

    def pick(self, *a):
        return self.r.choice(a)

    def const(self, w):
        v = self.r.getrandbits(w) if self.r.random() < 0.7 else self.pick(0, 1, (1 << w) - 1)
        if self.r.random() < 0.02 and w <= 16:
            return f"{w}'b" + "".join(self.pick("0", "1", "x", "z") for _ in range(w))
        return f"{w}'{self.pick('', 's') if self.r.random() < 0.2 else ''}h{v:x}"

    def span(self, n, hi, lo):
        return f"[{lo}:{hi}]" if n in self.up else f"[{hi}:{lo}]"

    def leaf(self, sc):
        n, w, kind = self.r.choice(sc)
        if kind == "mem":
            return f"{n}[{self.index(sc)}]"
        if w > 1 and self.r.random() < 0.3:
            q = self.r.random()
            if q < 0.4:
                return f"{n}[{self.r.randrange(w)}]"
            if q < 0.6:
                return f"{n}[{self.index(sc)}]"
            if q < 0.8:
                lo = self.r.randrange(w)
                return n + self.span(n, self.r.randrange(lo, w), lo)
            k = self.r.randrange(1, w + 1)
            return f"{n}[{self.index(sc)} {self.pick('+:', '-:')} {k}]"
        return n

    def index(self, sc):
        small = [s for s in sc if s[1] <= 6 and s[2] != "mem"]
        if small and self.r.random() < 0.8:
            return self.r.choice(small)[0]
        return self.expr(sc, 1) if self.r.random() < 0.3 else str(self.r.randrange(8))

    def expr(self, sc, d):
        if d <= 0 or self.r.random() < 0.15:
            return self.leaf(sc) if self.r.random() < 0.8 else self.const(self.pick(1, 3, 8, 16, 32, 40))
        e = lambda: self.expr(sc, d - 1)
        q = self.r.random()
        if q < 0.5:
            op = self.pick("+", "-", "&", "|", "^", "~^", "+", "^", "*", "<<", ">>", ">>>", "<<<")
            if op in ("<<", ">>", ">>>", "<<<"):
                return f"({e()} {op} {self.index(sc)})"
            return f"({e()} {op} {e()})"
        if q < 0.6:
            return f"({e()} {self.pick('<', '<=', '>', '>=', '==', '!=', '===', '!==', '&&', '||')} {e()})"
        if q < 0.7:
            return f"({self.pick('~', '-', '!', '&', '|', '^', '~&', '~|', '~^')}{e()})"
        if q < 0.82:
            return f"({e()} ? {e()} : {e()})"
        if q < 0.9:
            return "{" + ", ".join(f"({self.leaf(sc)})" for _ in range(self.r.randrange(1, 3))) + "}"
        if q < 0.93:
            return "{" + str(self.r.randrange(1, 4)) + "{" + self.leaf(sc) + "}}"
        if q < 0.97:
            return f"$signed({e()})" if self.r.random() < 0.6 else f"$unsigned({e()})"
        return f"({e()} {self.pick('/', '%')} {e()})"

    def total(self, sc):  # total width of an expression stays within 64: leaves of at most 20 bits mostly
        return self.expr(sc, self.r.randrange(1, 4))

    def stmt(self, sc, targets, d, op):
        q = self.r.random()
        ind = "      "
        if d > 0 and q < 0.35:
            s = f"{ind}if ({self.expr(sc, 2)}) begin\n{self.stmts(sc, targets, d - 1, op)}{ind}end\n"
            if self.r.random() < 0.6:
                s += f"{ind}else begin\n{self.stmts(sc, targets, d - 1, op)}{ind}end\n"
            return s
        if d > 0 and q < 0.5:
            n, w, k = self.r.choice([s for s in sc if s[2] != "mem"])
            kw = self.pick("case", "case", "casez", "casex")
            w = min(w, 4)
            s = f"{ind}{kw} ({n}{self.span(n, w - 1, 0) if self.wide(n, sc) > w else ''})\n"
            for _ in range(self.r.randrange(1, 5)):
                lab = f"{w}'b" + "".join(self.pick("0", "1", "0", "1", "?" if kw != "case" else "0") for _ in range(w))
                s += f"{ind}{lab}: begin\n{self.stmts(sc, targets, d - 1, op)}{ind}end\n"
            if self.r.random() < 0.7:
                s += f"{ind}default: begin\n{self.stmts(sc, targets, d - 1, op)}{ind}end\n"
            return s + f"{ind}endcase\n"
        n, w, kind = self.r.choice(targets)
        if kind == "mem":
            if self.r.random() < 0.15 and op == "<=":
                return f"{ind}for (i = 0; i < {self.r.randrange(2, 9)}; i = i + 1) {n}[i] {op} {self.expr(sc, 1)} + i;\n"
            return f"{ind}{n}[{self.index(sc)}] {op} {self.total(sc)};\n"
        t = n
        if w > 1 and self.r.random() < 0.25:
            q = self.r.random()
            if q < 0.4:
                t = f"{n}[{self.r.randrange(w)}]"
            elif q < 0.7:
                lo = self.r.randrange(w)
                t = n + self.span(n, self.r.randrange(lo, w), lo)
            elif q < 0.85:
                t = f"{n}[{self.index(sc)}]"
            else:
                t = f"{n}[{self.index(sc)} +: {self.r.randrange(1, w + 1)}]"
        return f"{ind}{t} {op} {self.total(sc)};\n"

    def wide(self, n, sc):
        return next(s[1] for s in sc if s[0] == n)

    def stmts(self, sc, targets, d, op):
        return "".join(self.stmt(sc, targets, d, op) for _ in range(self.r.randrange(1, 4)))

    def cell(self):
        r = self.r
        self.regs = [(f"r{i}", self.pick(1, 1, 2, 3, 4, 5, 8, 8, 13, 16, 20, 32), "reg") for i in range(r.randrange(2, 7))]
        self.mems = [(f"m{i}", self.pick(1, 4, 8, 16), "mem", self.pick(3, 4, 8, 16, 20, 32)) for i in range(self.pick(0, 0, 1, 2))]
        self.wires = [(f"w{i}", self.pick(1, 1, 3, 4, 8, 16, 32), "wire") for i in range(r.randrange(1, 5))]
        self.combs = [(f"c{i}", self.pick(1, 2, 4, 8, 16), "reg") for i in range(self.pick(0, 1, 1, 2))]
        ins = [("d", 8, "in"), ("en", 1, "in"), ("rst", 1, "in"), ("seed", 16, "in")]
        ident = [(n, w, k) for n, w, k, _ in self.mems]
        state = self.regs + ident + ins
        s = "module cell_t(input clk, input rst, input en, input [7:0] d, input [15:0] seed, output [31:0] q);\n  integer i;\n"
        sg = lambda: "signed " if r.random() < 0.25 else ""
        for n, w, _ in self.regs + self.combs:
            if w > 1 and r.random() < 0.15:
                self.up.add(n)
            s += f"  reg {sg()}{self.span(n, w - 1, 0)} {n};\n"
        for n, w, _, dep in self.mems:
            s += f"  reg [{w-1}:0] {n} [0:{dep-1}];\n"
        for n, w, _ in self.wires:
            s += f"  wire {sg()}[{w-1}:0] {n};\n"
        seen = list(state)
        for n, w, _ in self.wires:
            if w > 1 and r.random() < 0.3:  # by parts
                cut = r.randrange(1, w)
                s += f"  assign {n}[{w-1}:{cut}] = {self.total(seen)};\n  assign {n}[{cut-1}:0] = {self.total(seen)};\n"
            elif w == 1 and r.random() < 0.4:
                s += f"  {self.pick('and', 'or', 'xor', 'nand', 'nor', 'xnor')} ({n}, {', '.join(self.bit(seen) for _ in range(2))});\n"
            else:
                s += f"  assign {n} = {self.total(seen)};\n"
            seen.append((n, w, "wire"))
        for n, w, k in self.combs:
            s += f"  always @* begin\n      {n} = {self.total(seen)};\n{self.stmts(seen, [(n, w, k)], 1, '=')}  end\n"
            seen.append((n, w, k))
        owned = self.regs + ident
        r.shuffle(owned)
        blocks = r.randrange(1, 4)
        for b in range(blocks):
            t = owned[b::blocks]
            if not t:
                continue
            ev = self.pick("posedge clk", "posedge clk", "posedge clk", "posedge clk or posedge rst", "negedge clk")
            reset = r.random() < 0.93
            s += f"  always @({ev}) begin\n"
            if reset:
                s += "      if (rst) begin\n"
                for n, w, k in t:
                    if k != "mem":
                        s += f"      {n} <= {self.pick('0', 'seed', self.const(w))};\n"
                    elif r.random() < 0.85:
                        dep = next(m[3] for m in self.mems if m[0] == n)
                        s += f"      for (i = 0; i < {dep}; i = i + 1) {n}[i] <= seed + i;\n"
                s += "      end else begin\n"
            s += self.stmts(seen, t, 2, "<=") + ("      end\n" if reset else "") + "  end\n"
        parts = [n for n, w, k in self.regs + self.wires + self.combs]
        if r.random() < 0.4:  # a flip-flop module per bit
            w = self.pick(3, 4, 8, 16, 32, 40)
            a, b = r.randrange(w), r.randrange(w)
            bit = lambda: self.pick(f"t[j]", f"t[(j + {a}) % {w}]", f"t[(j + {b}) % {w}]", "seed[j % 16]", "d[j % 8]", "en", "t[0]", f"t[{w-1}]", "d[0]", "x[j]")
            op = lambda: self.pick("^", "&", "|", "~^")
            s += f"  wire [{w-1}:0] t, x;\n  genvar j;\n  generate for (j = 0; j < {w}; j = j + 1) begin : b\n    wire n;\n"
            s += f"    assign x[j] = {self.pick('t[j]', '~t[j]', f't[(j + {a}) % {w}]')} {op()} {self.pick('seed[j % 16]', 'en', 'd[2]', f't[(j + {b}) % {w}]')};\n"
            s += f"    assign n = {self.pick('', '~')}({bit()} {op()} {bit()}) {op()} ({bit()} ? {bit()} : {bit()});\n"
            s += f"    ff f(.clk(clk), .rst(rst), .en({self.pick('en', 'd[1]', 'seed[j % 16]', 'x[j]', 'd[1:0] == 0')}), .d(n), .q(t[j]));\n  end endgenerate\n"
            parts.append("t")
        s += "  assign q = " + " ^ ".join(f"({p})" for p in parts) + ";\nendmodule\n"
        return s

    def bit(self, sc):
        n, w, k = self.r.choice([s for s in sc if s[2] != "mem"])
        return n if w == 1 else f"{n}[{self.r.randrange(w)}]"

    def looking(self, n):
        """A statement of a bench that reads the design, or drives it, between two edges."""
        r = self.r
        at = self.pick("0", str(r.randrange(n)), "sel", f"i % {n}")
        reg = r.choice(self.regs)
        what = self.pick(f"q[{at}]", f"q[{at}]", "qs", "qs", f"q[{at}][{r.randrange(8)}:0]", f"u[{r.randrange(n)}].c.{reg[0]}" if reg[0] not in self.up else "qs", f"{{qs[3:0], q[{at}][7:4]}}")
        return self.pick(
            f"sum = {{sum[30:0], sum[31]}} ^ {what};",
            f"sum = {{sum[30:0], sum[31]}} ^ {what};",
            f"sum = sum + {what};",
            f"if ({what} & 1) cnt = cnt + 1;",
            f"if ({what} == 0) cnt = cnt + 3; else sum = sum ^ cnt;",
            f"sel = (sel + 1) % {n};",
            f"sel = sum[7:0] % {n};",
            f"d = d * 5 + {what};",
            f"en = sum[{r.randrange(32)}];",
            "draw;",
            f"if (sum[{r.randrange(32)}:0] == {r.randrange(4)}) show;",
            f"if (i == {r.randrange(60)}) $display(\"%0t %h %h\", $time, sum, {what});",
            f"rst = (i == {r.randrange(60)});")

    def watching_loop(self, n):
        r = self.r
        few = [self.looking(n) for _ in range(r.randrange(1, 4))]   # the same few statements at up to four places
        some = lambda: " ".join(r.choice(few) for _ in range(self.pick(0, 0, 1, 1, 2)))
        up, down = self.pick("#5", "#5", "#1", "#0", ""), self.pick("#5", "#5", "#3")
        body = f"{some()} {up} clk = 1; {some()} {self.pick('', '', '#1', '#2')} {some()} {down} clk = 0; {some()}"
        if r.random() < 0.2:
            body = f"{some()} #5 clk = ~clk; {some()}"
        times = r.randrange(1, 90)
        head = self.pick(f"i = 0; repeat ({times})", f"for (i = 0; i < {times}; i = i + 1)", f"i = 0; while (i < {times} && cnt < {r.randrange(1, 200)})")
        count = "" if head.startswith("for") else " i = i + 1;"
        return f"    {head} begin {body}{count} end\n    $display(\"%0t %h %h\", $time, sum, cnt); clk = 0; {self.pick('#1', '#0', '')} show;\n"

    def source(self):
        r = self.r
        n = self.pick(1, 1, 2, 3, 5, 8, 17, 40)
        cell = self.cell()
        s = cell if "    ff f(" not in cell else cell + "module ff(input clk, input rst, input en, input d, output reg q);\n  always @(posedge clk) if (rst) q <= 1'b%d; else if (en) q <= d;\nendmodule\n" % r.getrandbits(1)
        s += f"module top;\n  parameter N = {n};\n  reg clk, rst, en;\n  reg [7:0] d;\n  reg [31:0] s;\n  wire [31:0] q [0:N-1];\n  genvar g;\n"
        same = r.random() < 0.3
        s += f"  generate for (g = 0; g < N; g = g + 1) begin : u\n    cell_t c(.clk(clk), .rst(rst), .en(en), .d(d), .seed(16'h1357 + {'0' if same else 'g * 291'}), .q(q[g]));\n  end endgenerate\n"
        s += "  integer k, i, sel; reg [31:0] sum, cnt;\n  wire [31:0] qs = q[sel];\n"
        s += "  task show; begin sum = 0; for (k = 0; k < N; k = k + 1) sum = {sum[30:0], sum[31]} ^ q[k]; $display(\"%0t %h %h %h\", $time, sum, q[0], q[N-1]); end endtask\n"
        s += "  task draw; begin s = {s[30:0], s[31] ^ s[21] ^ s[1] ^ s[0]}; d = s[7:0]; en = s[9]; end endtask\n"
        # (rst last: its edge wakes blocks that read logic behind en and d)
        style = self.pick("windows", "windows", "each", "driven", "watch", "poke", "observe", "observe", "observe")
        s += "  initial begin\n    clk = 0; en = 0; d = 0; s = 32'h%x; sel = 0; sum = 0; cnt = 0; rst = 1;\n" % (r.getrandbits(32) | 1)
        s += "    repeat (3) begin #5 clk = 1; #5 clk = 0; end\n    rst = 0;\n"
        if style == "each":
            s += "    repeat (60) begin draw; #5 clk = 1; #5 clk = 0; show; end\n"
        elif style == "observe":
            loops = "".join(self.watching_loop(n) for _ in range(r.randrange(1, 5)))
            s += loops
            if any(w in loops for w in (" en = ", " d = ", " rst = ", " draw;")):
                s += "  // race: the bench writes an input beside an edge, and a block of that edge reads logic behind it\n"
        elif style in ("windows", "poke"):
            for i in range(r.randrange(2, 7)):
                s += f"    draw; repeat ({r.randrange(1, 90)}) begin #5 clk = 1; #5 clk = 0; end\n    show;\n"
                if style == "poke":
                    reg = r.choice(self.regs)
                    s += f"    u[{r.randrange(n)}].c.{reg[0]} = {self.const(reg[1])}; show;\n"
                if r.random() < 0.3:
                    s += "    rst = 1; #1 show; rst = 0;\n"
        else:
            s += "    repeat (80) begin #5 clk = 1; #5 clk = 0; end\n    show;\n"
        s += "    $finish;\n  end\n"
        if style == "driven":
            a, b = self.pick('<=', '=', '<= #1'), self.pick('<=', '=')
            if "=" in (a, b):
                s += "  // race: a block writes with `=` what blocks of the same edge read\n"
            s += f"  always @(posedge clk) begin d {a} d * 5 + 3; en {b} d[2]; end\n"
            if r.random() < 0.5:
                s += "  always @(posedge clk) if (d[1:0] == 0) show;\n"
        if style == "watch":
            s += f"  always @({self.pick('q[0]', 'posedge q[0][0]', 'negedge clk')}) $display(\"w %0t %h\", $time, q[0]);\n"
        if "// race" not in s and any(w in s for w in ("always @(q[0])", "always @(posedge q[0][0])")):
            s += "  // race: the net it waits for takes values on its way that depend on the order of evaluation\n"
        if "negedge clk" in s and "// race" not in s:
            s += "  // race: the bench writes rst, d and en right after `clk = 0`, and a block of that edge reads them or a net behind them\n"
        return s + "endmodule\n"


class NoResult(Exception):
    """A run that the machine ended twice (memory, for the most part), or that ran out of time: nothing to compare."""


def run_in(cwd, seconds, cmd, env):
    """(status, stdout, stderr); a linker or program that the compiler started and the machine killed counts as the compiler killed."""
    name = " ".join(os.path.basename(c) for c in cmd)
    for _ in range(2):
        try:
            p = subprocess.run(cmd, capture_output=True, text=True, timeout=seconds, cwd=cwd, env={**os.environ, **env})
        except subprocess.TimeoutExpired:
            raise NoResult("timeout", f"`{name}` ran for {seconds} s")
        if p.returncode not in (-9, 137) and not (p.returncode and ("signal 9" in p.stderr or "failed with status 137" in p.stderr)):
            return p.returncode, p.stdout, p.stderr
        time.sleep(5)
    raise NoResult("killed", f"`{name}` was killed twice")


def one(job):
    try:
        return (modelled if job[4:] and job[4] in MODELLED and not APPLICATION and not SAVE else compare)(job)
    except NoResult as r:
        return job[0], *r.args


DUMP = False   # --dump


def watched(dump, shared):
    """A dump without the variables of its functions, nor `i` if several loops use it: who was the last in a time step is not laid down."""
    inside, codes, lines = [], set(), []
    for line in dump.splitlines(True):
        w = line.split()
        if w[:1] == ["$scope"]:
            inside.append(w[1] == "function" or (inside and inside[-1]))
        elif w[:1] == ["$upscope"]:
            if inside.pop():
                continue
        if inside and (inside[-1] or (shared and w[0] == "$var" and w[4] == "i")):
            if w[0] == "$var":
                codes.add(w[3])
            continue
        if w and not w[0].startswith(("$", "#")) and (w[1] if w[0][0] in "br" and len(w) > 1 else w[0][1:]) in codes:
            continue
        lines.append(line)
    return "".join(x for x, y in zip(lines, lines[1:] + [""]) if not (x[0] == "#" and y[:1] in ("#", "")))


SAVE = HOLDS = False   # --save, --holds


def dumped(text):
    """The variables and nets below `top` that a dump names: (path, kind, width)."""
    scopes, found = [], []
    for line in text.split("$enddefinitions")[0].splitlines():
        w = line.split()
        if w[:1] == ["$scope"]:
            scopes.append((w[1], w[2]))
        elif w[:1] == ["$upscope"]:
            scopes.pop()
        elif w[:1] == ["$var"] and w[1] in ("reg", "wire") and len(scopes) > 1 and scopes[0][1] == "top" and all(k in ("module", "begin") for k, _ in scopes):
            if re.fullmatch(r"\w+", w[4]):
                found.append((".".join(n for _, n in scopes) + "." + w[4], w[1], int(w[2])))
    return found


def holds(r, save, when, names, src):
    """Forces and procedural assignments that end: most of them shortly before `save`, when the state is saved, some after it, and
    most of them on what `always @*` blocks assign: such a variable keeps the value until its block runs again."""
    blocks = re.findall(r"always @ ?(?:\(\*\)|\*)(.*?)(?=\b(?:always|initial|assign|endmodule)\b)", src, re.S)
    logic = {v for b in blocks for v in re.findall(r"(\w+)\s*(?:\[[^]]*\]\s*)?=(?!=)", b)}
    first = [n for n in names if n[0].split(".")[-1] in logic]
    near = lambda: int((save + 2) ** r.random())
    text = ""
    for path, kind, width in dict.fromkeys(r.choice(first if first and r.random() < 0.8 else names) for _ in range(r.randrange(2, 9))):
        begin, end = ("assign", "deassign") if kind == "reg" and r.random() < 0.3 else ("force", "release")
        last = max(save + near() if r.random() < 0.3 else save - near(), 2)
        first = max(last - near(), 1)
        text += f"  initial begin #{when(first)} {begin} {path} = {width}'h{r.getrandbits(width):x}; #{when(last - first)} {end} {path}; end\n"
    return "module holds_;\n" + text + "endmodule\n"


def saving(seed, src, ticks, again="again", names=()):
    """The design with a module beside it that saves its state, about when `ticks` have passed; with `names` another that holds some of these."""
    r = random.Random(seed * 7 + 1)
    scale = re.search(r"`timescale\s+(\d+)\s*(\w+)\s*/\s*(\d+)\s*(\w+)", src)
    power = {"s": 0, "ms": -3, "us": -6, "ns": -9, "ps": -12, "fs": -15}
    unit = int(scale[1]) * 10.0 ** power[scale[2]] if scale else 1.0
    steps = int(scale[3]) * 10.0 ** power[scale[4]] if scale else 1.0
    when = lambda t: f"{t * steps / unit:.6f}".rstrip("0").rstrip(".") or "0"
    moment = r.randrange(ticks + 1)
    at = when(moment)
    save = '$save("d.sav"); $display("SAVED");'
    clock = re.search(r"module top;(?:(?!endmodule).)*?\breg (?:\[[^]]*\] )?clk\b", src, re.S)
    how = r.choice(["plain", "late", "fork", "task"] + ["edge", "edge"] * bool(clock))
    body = {
        "plain": f"#{at} {save} #3 $display(\"behind it\");",
        "late": f"x = 5; #{at} x <= #7 x + 1; #0 {save} $display(\"x %0d\", x); #9 $display(\"x %0d\", x);",
        "fork": f"x = 1; #{at} fork #3 $display(\"one %0d\", x); begin {save} x = x + 1; end @(x) $display(\"two %0d\", x); join $display(\"all\");",
        "task": f"#{at} wait_(4);",
        "edge": f"x = 0;"}[how]
    beside = (f"  always @({r.choice(['posedge', 'negedge'])} top.clk) if ($realtime >= {at} && x === 0) begin x = 1; {save} end\n"
              if how == "edge" else "")
    return src + f"""
module saves_;
  integer x;
  task automatic wait_(input integer n); integer k; begin
    k = 3 * n;
    repeat (2) begin if (k == 3 * n) begin {save} end #2 k = k + n; end
    $display("k %0d", k);
  end endtask
  initial if ($test$plusargs("{again}")) $restart("d.sav"); else begin {body} end
{beside}endmodule
""" + (holds(r, moment, when, names, src) if names else "")


def restarted(seed, src, vera, keep, programs, job_kind):
    """One design with a $save, and what the runs do that go on from the state."""
    with tempfile.TemporaryDirectory() as t:
        path = lambda name: os.path.join(t, name)
        written = lambda: [f for f in sorted(os.listdir(t)) if f.endswith((".vcd", ".evcd", ".txt"))]
        def run(cmd, **env):
            status, out, err = run_in(t, 120, cmd, env)
            files = {f: re.sub(rb"^\$date.*", b"", open(path(f), "rb").read(), count=1) for f in written()}
            return status, out, files, err
        # How long it runs, by a dump.
        open(path("d.v"), "w").write(src if "$dumpvars" in src else src + '\nmodule ends_; initial begin $dumpfile("d.vcd"); $dumpvars(%s); end endmodule\n' % ("0, top" if HOLDS else "1"))
        a = run([vera, "-w", "--run", "d.v"])
        times = re.findall(rb"^#(\d+)", a[2].get("d.vcd", b""), re.M)
        if a[0] == 1 or not times:
            return seed, "refused" if a[0] == 1 else "none", a[3][:200] or "nothing is dumped"
        text = saving(seed, src, int(times[-1]), names=dumped(a[2]["d.vcd"].decode(errors="replace")) if HOLDS else ())
        open(path("d.v"), "w").write(text)
        hosts = {"--run": ([vera, "-w", "--verify-each", "--run", "d.v"], {}), "event queue": ([vera, "-w", "--run", "d.v"], {"VERA_DIG_PLAN": "0"})}
        if programs:
            c = run([vera, "-w", "--verify-each", "--emit=exe", "-o", "d", "d.v"])
            if c[0]:
                return seed, "build", c[3][-800:]
            hosts["program"] = (["./d"], {})
        whole = {}
        for name, (cmd, env) in hosts.items():
            for old in written():
                os.remove(path(old))
            whole[name] = run(cmd, **env)
            if "SAVED" not in whole[name][1]:
                return seed, "none", "it ended before"
            if "made no progress" in whole[name][3]:
                return seed, "none", "a loop without time: how many statements it gets begins anew with a run"
            os.mkdir(path("of " + name))
            for file in written() + ["d.sav"]:
                shutil.copy(path(file), path("of " + name))
        if "program" in whole and whole["program"][:3] != whole["--run"][:3]:   # (it takes races as --run does)
            if keep:
                os.makedirs(keep, exist_ok=True)
                open(os.path.join(keep, f"{seed}.v"), "w").write(text)
            (_, out, files, _), (_, wanted, others, _) = whole["program"], whole["--run"]
            return seed, "DIFFERS", "the program from --run, before anybody goes on: " + ("output" if out != wanted else next((f for f in {**files, **others} if files.get(f) != others.get(f)), "status"))
        # To save is not to change anything. (The lines of a time step in any order: a process with a $save is a thread.)
        if "// race" not in src and job_kind != "benches":
            open(path("d.v"), "w").write(text.replace('$save("d.sav");', ";"))
            for old in written():
                os.remove(path(old))
            without = run(hosts["--run"][0])
            open(path("d.v"), "w").write(text)
            one, other = ((status, sorted(out.splitlines()), files) for status, out, files, _ in (without, whole["--run"]))
            if one != other:
                if keep:
                    os.makedirs(keep, exist_ok=True)
                    open(os.path.join(keep, f"{seed}.v"), "w").write(text)
                return seed, "DIFFERS", "the run that saves from one that does not"
        for saver in hosts:
            for host, (cmd, env) in hosts.items():
                if (saver == "event queue") != (host == "event queue") or whole[saver][:3] != whole[host][:3]:
                    continue   # (another plan; or two that differ without a $save: a race)
                def again():
                    for old in written():
                        os.remove(path(old))
                    shutil.copytree(path("of " + saver), t, dirs_exist_ok=True)
                    return run(cmd + ["+again"], **env)
                is_ = again()
                while there := re.search(r"`([^`]+)` is there already, and the run had written nothing", is_[3]):   # (it does not write over that)
                    os.remove(path(os.path.join("of " + saver, there[1])))
                    is_ = again()
                want = whole[host]
                rest = want[1][want[1].index("SAVED"):]
                # (At time 0 others may print before the statement that restarts.)
                said = is_[1][:-len(rest)] if is_[1].endswith(rest) and want[1].startswith(is_[1][:-len(rest)]) else None
                if said is not None and (is_[0], is_[2]) == (want[0], want[2]):
                    continue
                if keep:
                    os.makedirs(keep, exist_ok=True)
                    open(os.path.join(keep, f"{seed}.v"), "w").write(text)
                what = "output" if said is None or is_[0] != want[0] else next(f for f in {**want[2], **is_[2]} if is_[2].get(f) != want[2].get(f))
                lines, wanted = (is_[1].splitlines(), rest.splitlines()) if what == "output" else ([l.decode(errors="replace") for l in x[2].get(what, b"").splitlines()] for x in (is_, want))
                at = next((i for i, (p, q) in enumerate(zip(lines, wanted)) if p != q), min(len(lines), len(wanted)))
                return seed, "DIFFERS", f"{host} from the state of {saver}, {what} line {at + 1}: `{lines[at] if at < len(lines) else ''}` uninterrupted `{wanted[at] if at < len(wanted) else ''}` (status {is_[0]} {want[0]}) {next((l for l in is_[3].splitlines() if 'restart' in l), '')[:200]}"
    return seed, "same", ""


def compare(job):
    seed, vera, keep, programs = job[:4]
    if job[4:] == ("blocks",):   # half of them read the output every cycle
        import digital_rtl
        src = digital_rtl.source(f"{'obs-' if seed % 2 else ''}mix:{seed}:{2 + seed % 15}:{60 + seed % 7 * 20}")[0]
    elif job[4:] and job[4] in MODELLED:
        import digital_formats
        import verilog_model as vm
        src = digital_formats.Formats(seed).program()[0] if job[4] == "formats" else vm.program(seed)[0] if job[4] == "exprs" else vm.Clocks(seed).program()[0] if job[4] == "clocks" else vm.Races(seed).source()
    elif job[4:]:
        src = __import__(f"digital_{job[4]}").source(seed)
    else:
        src = Gen(seed).source()
    if DUMP and "$dumpvars" not in src and "module top;" in src:
        how = ["$dumpvars;", "$dumpvars(0, top);", f"$dumpvars({seed // 8 % 3 + 1}, top);", f"$dumpvars; #{seed % 40 * 5 + 3} $dumpoff; #{seed % 7 * 5 + 5} $dumpon;", "$dumpvars;", "#23 $dumpvars;", "$dumpvars; #53 $dumpall;", "$dumpvars;" if "function" in src else "$dumplimit(20000); $dumpvars;"][seed % 8]
        src = src.replace("module top;", f'module top; initial begin $dumpfile("d.vcd"); {how} end', 1)
    if SAVE:
        return restarted(seed, src, vera, keep, programs, job[4] if job[4:] else "designs")
    with tempfile.TemporaryDirectory() as t:
        v, exe = os.path.join(t, "d.v"), os.path.join(t, "d")
        open(v, "w").write(src)

        def run(cmd, **env):
            status, out, err = run_in(t, 120, cmd, env)
            dump = os.path.join(t, "d.vcd")
            if os.path.exists(dump):   # (all but its date)
                text = watched(open(dump).read().split("$end", 1)[1], src.count("(i = ") > 1)
                out += text[:text.rindex("\n#")] if "// race: a block ends the run" in src and "\n#" in text else text
                os.remove(dump)
            return status, out, err

        def differs(what, x, y):
            if keep:
                os.makedirs(keep, exist_ok=True)
                open(os.path.join(keep, f"{seed}.v"), "w").write(src)
            la, lb = x[1].splitlines(), y[1].splitlines()
            at = next((i for i, (p, q) in enumerate(zip(la, lb)) if p != q), min(len(la), len(lb)))
            return f"line {at + 1}: {what[0]} `{la[at] if at < len(la) else ''}` {what[1]} `{lb[at] if at < len(lb) else ''}` (status {x[0]} {y[0]})"
        if APPLICATION:
            how = {"STEP": str(1 + seed % 13), "REASON": str(REASONS[seed % len(REASONS)]), "STATEMENTS": str(int(seed % 3 == 0))}
            a = run([vera, "-w", "--run", "--vpi=" + APPLICATION, "d.v"], **how)
            if a[0] == 1:
                return seed, "refused", a[2]
            c = run([vera, "-w", "--verify-each", "--emit=exe", "--vpi=" + APPLICATION, "-o", exe, "d.v"])
            if c[0]:
                return seed, "build", c[2][-800:]
            os.remove(v)
            b = run([exe], **how)
            return (seed, "same", "") if a[:2] == b[:2] and "it is interpreted" not in b[2] else (seed, "DIFFERS", differs(("--run", f"program {how}"), a, b))
        a = run([vera, "-w", "--verify-each", "--run", "d.v"])
        if a[0] == 1:
            return seed, "refused", a[2]

        plain = run([vera, "-w", "--run", "d.v"], VERA_DIG_PLAN="0")   # the event queue alone, without the static schedule
        def alike(x, y):   # the lines of a time step in any order, where several blocks print
            return x[:2] == y[:2] or ("// prints" in src and x[0] == y[0] and sorted(x[1].splitlines()) == sorted(y[1].splitlines()))
        if not alike(plain, a) and "// race" not in src and job[4:] != ("benches",):   # 11.4.2 leaves the order of a race open
            return seed, "DIFFERS", differs(("event queue", "schedule"), plain, a)
        if not programs:
            return seed, "same", ""
        c = run([vera, "-w", "--verify-each", "--emit=exe", "-o", exe, "d.v"])
        note = next((l.split(":", 1)[1] for l in c[2].splitlines() if "digital components" in l), "")
        if c[0]:
            return seed, "build", c[2][-800:]
        b = run([exe])
        if a[:2] != b[:2]:
            return seed, "DIFFERS", differs(("--run", "program"), a, b) + note
        two = run([exe], VERA_DIG_THREADS="2")
        if a[:2] != two[:2]:
            return seed, "DIFFERS", differs(("--run", "program with 2 threads"), a, two) + note
        if TURNS:
            core, link = turns(vera)
            c = run(core)
            if "error[VA0902]" not in c[2]:
                c = c if c[0] else run(link)
                if c[0]:
                    return seed, "build", c[2][-800:]
                c = run(["./t"])
                # Something outside may write into such a design, so its plan is another one than that of --run (11.4.2, as above).
                if (a[0] != 0, a[1]) != (c[0] != 0, c[1]) and "// race" not in src and job[4:] != ("benches",):
                    return seed, "DIFFERS", differs(("--run", "digital file"), a, c) + note
        ran = next((l for l in b[2].splitlines() if l.startswith("digital run:")), "")
        note += " | " + ran
        if " none:" not in note and "entered 0 times" in ran:
            return seed, "idle", note
        return seed, "none" if " none:" in note else "same", note


APPLICATION = None   # --vpi: tests/vpi/inputs/observe.c, built
TURNS = []   # --turns: the compiler


def turns(vera):
    """The digital file of d.v, and the host that runs it as ./t."""
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
    return ([vera, "-w", "--verify-each", "--emit=core", "--digital", "--name=design", "-o", "d.ll", "d.v"],
            [*TURNS, "-O2", "-I", root + "/runtime", "-o", "t", root + "/tests/host/turn_run.c", "d.ll", os.path.dirname(vera) + "/libvamscore.a", "-lm"])
REASONS = (7, 5, 6, 9, 30, 31)   # cbReadOnlySynch, cbAtStartOfSimTime, cbReadWriteSynch, cbAfterDelay, cbNBASynch, cbAtEndOfSimTime


MODELLED = ("exprs", "clocks", "races", "formats")


def modelled(job):
    """One design of verilog_model.py through every route: `--run`, the event queue, the program."""
    import digital_formats
    import verilog_model as vm
    seed, vera, keep, programs, kind = job
    if kind == "exprs":
        src, want = vm.program(seed)
    elif kind == "clocks":
        src, want = vm.Clocks(seed).program()
    elif kind == "formats":
        src, want = digital_formats.Formats(seed).program()
    else:
        races = vm.Races(seed)
        src, want = races.source(), None

    def judge(out):
        if want is None:
            return races.check(out)
        if out == want:
            return ""
        a, b = out.splitlines(), want.splitlines()
        at = next((i for i, (p, q) in enumerate(zip(a, b)) if p != q), min(len(a), len(b)))
        return f"line {at + 1}: `{a[at] if at < len(a) else ''}`, the standard `{b[at] if at < len(b) else ''}`"
    with tempfile.TemporaryDirectory() as t:
        open(os.path.join(t, "d.v"), "w").write(src)

        sides = [("--run", [vera, "-w", "--verify-each", "--run", "d.v"], {}), ("event queue", [vera, "-w", "--run", "d.v"], {"VERA_DIG_PLAN": "0"})]
        if programs:
            sides += [("build", [vera, "-w", "--verify-each", "--emit=exe", "-o", "d", "d.v"], None), ("program", ["./d"], {}), ("program with 2 threads", ["./d"], {"VERA_DIG_THREADS": "2"})]
        if TURNS:
            core, link = turns(vera)
            sides += [("build", core, None), ("build", link, None), ("digital file", ["./t"], {})]
        for name, cmd, env in sides:
            status, out, err = run_in(t, 300, cmd, env or {})
            why = err[:400] if status else "" if env is None else judge(out)
            if why:
                if keep:
                    os.makedirs(keep, exist_ok=True)
                    open(os.path.join(keep, f"{kind}{seed}.v"), "w").write(src)
                return seed, "DIFFERS", f"{name}: {why}"
    return seed, "same", ""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vera", required=True)
    ap.add_argument("--seeds", default="1..60")
    ap.add_argument("--keep", default="")
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--kind", choices=["designs", "blocks", "benches", "functions", "habits", "buses", "instances", "meshes", "constructs", "exprs", "clocks", "races", "formats", "lists", "moments", "delays", "events", "saves"], default="designs")
    ap.add_argument("--no-programs", action="store_true", help="only --run, with and without the static schedule")
    ap.add_argument("--vpi", nargs="?", const="inputs/observe.c", help="with a VPI application of tests/vpi (needs cc): one that looks at everything, or uncalled.c, which nobody calls: the program against --run")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--dump", action="store_true", help="every bench writes a value change dump, which is compared too")
    ap.add_argument("--save", action="store_true", help="the state of every run is saved, and others go on from there")
    ap.add_argument("--holds", action="store_true", help="with --save: forces and procedural assignments that end, on variables and nets of the design")
    ap.add_argument("--turns", metavar="CC", default="", help="also the digital file of --emit=core, called by tests/host/turn_run.c: CC compiles both, `clang` or `zig cc`")
    a = ap.parse_args()
    global DUMP, SAVE, HOLDS, TURNS
    DUMP, SAVE, HOLDS, TURNS = a.dump, a.save, a.holds, a.turns.split()
    if a.vpi:
        global APPLICATION
        root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
        APPLICATION = os.path.join(tempfile.mkdtemp(), "observe.so")
        subprocess.run(["cc", "-std=c99", "-O1", "-shared", "-fPIC", "-I", os.path.join(root, "include/vams/vpi"), os.path.join(root, "tests/vpi", a.vpi), "-o", APPLICATION], check=True)
    lo, hi = (a.seeds.split("..") + [a.seeds])[:2]
    os.environ["VERA_DIG_STATS"] = "1"
    count, bad, why = {}, [], {}
    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        jobs = [(s, os.path.abspath(a.vera), a.keep, not a.no_programs) for s in range(int(lo), int(hi) + 1)]
        if a.kind != "designs":
            jobs = [j + (a.kind,) for j in jobs]
        for seed, verdict, text in ex.map(one, jobs):
            count[verdict] = count.get(verdict, 0) + 1
            if verdict in ("DIFFERS", "build"):
                bad.append(seed)
                print(f"seed {seed}: {verdict}: {text}")
            elif verdict in ("killed", "timeout"):
                print(f"seed {seed}: {verdict}, not compared: {text}")
            elif verdict == "none":
                why[text.strip()] = why.get(text.strip(), 0) + 1
            elif a.verbose:
                print(f"seed {seed}: {verdict}{text[:300]}")
    # idle: it has kernels, but its state never was without x and z (or something watches it)
    print("digital fuzz: " + ", ".join(f"{n} {v}" for v, n in sorted(count.items())) + (" (none: no kernels)" if "none" in count else ""))
    for t, n in sorted(why.items(), key=lambda x: -x[1]):
        print(f"  {n:4} {t}")
    return 1 if bad or "timeout" in count else 0   # one that hangs is a fault, one that the machine killed is none


if __name__ == "__main__":
    sys.exit(main())
