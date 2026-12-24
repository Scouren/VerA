#!/usr/bin/env python3
"""Large designs without many equal instances, as Verilog, for measuring compiled digital programs.

    tools/digital_rtl.py rv32[:N]:CYCLES        tests/bench/rtl/rv32_soc.v: a RISC-V system that runs a program
    tools/digital_rtl.py crypto[:N]:CYCLES      tests/bench/rtl/crypto_soc.v: AES-128 and SHA-256 behind a DMA engine
    tools/digital_rtl.py mix:SEED:BLOCKS:CYCLES BLOCKS different blocks, generated: random logic, state
                                                machines, memories, wide buses, several clocks
    tools/digital_rtl.py KIND[:SIZE...]:CYCLES  the designs of tools/digital_untuned.py (ooo, noc, xbar, fir, tri, latch, ...)

Each has `module bench(clk, rst, sel, q)` and a bench `module top` that prints a checksum after CYCLES
cycles, as the designs of `vamsc-bench --source` (which tools/digital_race.py compares with Verilator) do; with
CYCLES = n the program takes their number as `+n=1000`. A prefix says how the bench uses the design:

    obs-   reads the output every cycle
    drv-   ... and writes an input every cycle
    rnd-   ... with $random(seed)
    dsp-   ... reads it, and prints the sum every 1000 cycles
    log-   ... prints it in every cycle
    vcd-   ... with a value change dump of everything
    gate-  ... writes an input, and gates the clock with a bit of it
    tb-    ... with processes of its own for the clock, the input, and the sum
"""
import importlib.util
import os
import random
import re
import sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

TOP = """
module top;
  reg clk, rst;
  reg [31:0] sel;
  wire [31:0] q;
  reg [31:0] sum;
  integer k, seed%(count)s;
  %(wires)s
  bench dut(.clk(%(clock)s), .rst(rst), .sel(sel), .q(q));
  initial begin
    clk = 0; rst = 1; sel = 0; sum = 0; seed = 1; %(first)s
    repeat (4) begin #5 clk = 1; #5 clk = 0; end
    %(settle)srst = 0;%(settled)s
    %(loop)s
    for (k = 0; k < %(words)d; k = k + 1) begin
      sel = k; #1;
      sum = {sum[30:0], sum[31]} ^ q;
    end
    $display("%%h", sum);
    $finish;
  end
endmodule
"""
TB = """
module top;
  reg clk, rst;
  reg [31:0] sel;
  wire [31:0] q;
  reg [31:0] sum;
  bench dut(.clk(clk), .rst(rst), .sel(sel), .q(q));
  always #5 clk = ~clk;
  always @(posedge clk) if (!rst) sel <= ({sel[30:0], sel[31]} + 32'h9e3779b9) & ~32'd2;
  always @(negedge clk) if (!rst) sum = {sum[30:0], sum[31]} ^ q;
  initial begin
    clk = 0; rst = 1; sel = 0; sum = 0;
    repeat (4) @(negedge clk);
    #1 rst = 0;
    repeat (%(cycles)d) @(negedge clk);
    #1 $display("%%h", sum);
    $finish;
  end
endmodule
"""
SUM = "sum = {sum[30:0], sum[31]} ^ q;"
NEXT = "sel = ({sel[30:0], sel[31]} + 32'h9e3779b9) & ~32'd2;"   # (word 6 of rv32 may be x)
CLOCK = "#5 clk = 1; #5 clk = 0;"
STYLES = {   # the loop of the bench
    "": "repeat (%d) begin " + CLOCK + " end",
    "obs": "repeat (%d) begin " + CLOCK + " " + SUM + " end",
    "drv": "repeat (%d) begin " + NEXT + " " + CLOCK + " " + SUM + " end",
    "rnd": "repeat (%d) begin sel = $random(seed) & ~32'd2; " + CLOCK + " " + SUM + " end",
    "dsp": "for (k = 0; k < %d; k = k + 1) begin " + CLOCK + " " + SUM + ' if (k %% 1000 == 999) $display("sum %%h", sum); end',
    "log": "for (k = 0; k < %d; k = k + 1) begin " + CLOCK + " " + SUM + ' $display("%%d %%h %%b", k, sum, q[7:0]); end',
    "vcd": "repeat (%d) begin " + CLOCK + " " + SUM + " end",
    "gate": "repeat (%d) begin " + NEXT + " en = sel[3] | sel[7]; " + CLOCK + " " + SUM + " end",
}
STYLES["tb"] = None


def bench(style, cycles, words, settle=False):
    """The text of module top. `cycles` "n": from the command line; `settle`: rst moves between the edges of clk."""
    if style == "tb":
        return TB % {"cycles": cycles}
    gate = style == "gate"
    first = "en = 1;" if gate else '$dumpfile("dump.vcd"); $dumpvars(0, top);' if style == "vcd" else ""
    if cycles == "n":
        first += ' if (!$value$plusargs("n=%d", n)) n = 1000;'
    return TOP % {"count": ", n" if cycles == "n" else "", "settle": "#1 " if settle else "", "settled": " #1;" if settle else "",
                  "wires": "reg en; wire gclk = clk & en;" if gate else "", "clock": "gclk" if gate else "clk", "first": first,
                  "loop": STYLES[style].replace("%d", "%s", 1) % cycles, "words": words}


def split_style(kind):
    style, dash, rest = kind.partition("-")
    return (style, rest) if dash and style in STYLES else ("", kind)


# ---- the assembler ------------------------------------------------------------------------------------
REGS = {f"x{i}": i for i in range(32)}
REGS.update({n: i for i, n in enumerate("zero ra sp gp tp t0 t1 t2 s0 s1 a0 a1 a2 a3 a4 a5 a6 a7 s2 s3 s4 s5 s6 s7 s8 s9 s10 s11 t3 t4 t5 t6".split())})
ALU = {"add": (0, 0), "sub": (0, 32), "sll": (1, 0), "slt": (2, 0), "sltu": (3, 0), "xor": (4, 0), "srl": (5, 0), "sra": (5, 32), "or": (6, 0), "and": (7, 0)}
BRANCH = {"beq": 0, "bne": 1, "blt": 4, "bge": 5, "bltu": 6, "bgeu": 7}
LOAD = {"lb": 0, "lh": 1, "lw": 2, "lbu": 4, "lhu": 5}
STORE = {"sb": 0, "sh": 1, "sw": 2}


def assemble(text):
    lines, labels, at = [], {}, 0
    for raw in text.splitlines():
        s = raw.split("#")[0].strip()
        m = re.match(r"(\w+):\s*(.*)", s)
        if m:
            labels[m.group(1)] = at
            s = m.group(2)
        if not s:
            continue
        op, _, rest = s.partition(" ")
        args = [x.strip() for x in rest.split(",")] if rest.strip() else []
        lines.append((at, op, args, raw.strip()))
        at += 8 if op == "li" and not -2048 <= int(args[1], 0) < 2048 else 4
    out = []
    for at, op, args, raw in lines:
        def imm(x):
            return labels[x] - at if x in labels else int(x, 0)

        def i_type(opc, f3, rd, rs1, v):
            assert -2048 <= v < 4096, raw
            return (v & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | opc

        def jal(rd, v):
            return (v >> 20 & 1) << 31 | (v >> 1 & 0x3FF) << 21 | (v >> 11 & 1) << 20 | (v >> 12 & 0xFF) << 12 | rd << 7 | 0x6F

        r = [REGS.get(x) for x in args]
        if op == "li":
            v = int(args[1], 0)
            if -2048 <= v < 2048:
                out.append((i_type(0x13, 0, r[0], 0, v), raw))
            else:
                hi = (v + 0x800) >> 12 & 0xFFFFF
                out.append((hi << 12 | r[0] << 7 | 0x37, raw))
                out.append((i_type(0x13, 0, r[0], r[0], (v & 0xFFF) - (0x1000 if v & 0x800 else 0)), ""))
        elif op == "mv":
            out.append((i_type(0x13, 0, r[0], r[1], 0), raw))
        elif op == "not":
            out.append((i_type(0x13, 4, r[0], r[1], -1), raw))
        elif op == "j":
            out.append((jal(0, imm(args[0])), raw))
        elif op == "jal":
            out.append((jal(r[0], imm(args[1])), raw))
        elif op == "ret":
            out.append((i_type(0x67, 0, 0, 1, 0), raw))
        elif op in ("lui", "auipc"):
            out.append(((int(args[1], 0) & 0xFFFFF) << 12 | r[0] << 7 | (0x37 if op == "lui" else 0x17), raw))
        elif op in ALU:
            f3, f7 = ALU[op]
            out.append((f7 << 25 | r[2] << 20 | r[1] << 15 | f3 << 12 | r[0] << 7 | 0x33, raw))
        elif op == "sltiu":
            out.append((i_type(0x13, 3, r[0], r[1], imm(args[2])), raw))
        elif op.endswith("i") and op[:-1] in ALU:
            f3, f7 = ALU[op[:-1]]
            out.append((i_type(0x13, f3, r[0], r[1], imm(args[2])) | f7 << 25, raw))
        elif op in BRANCH:
            v = imm(args[2])
            out.append(((v >> 12 & 1) << 31 | (v >> 5 & 0x3F) << 25 | r[1] << 20 | r[0] << 15 | BRANCH[op] << 12 | (v >> 1 & 15) << 8 | (v >> 11 & 1) << 7 | 0x63, raw))
        elif op in LOAD or op in STORE:
            m = re.match(r"(-?\w+)\((\w+)\)", args[1])
            v, base = int(m.group(1), 0), REGS[m.group(2)]
            if op in LOAD:
                out.append((i_type(3, LOAD[op], r[0], base, v), raw))
            else:
                out.append(((v >> 5 & 0x7F) << 25 | r[0] << 20 | base << 15 | STORE[op] << 12 | (v & 31) << 7 | 0x23, raw))
        else:
            raise SystemExit(f"assembler: {raw}")
    return out


def rv32(n, top):
    d = os.path.join(HERE, "tests", "bench", "rtl")
    code = assemble(open(os.path.join(d, "rv32_soc.s")).read())
    program = "\n".join(f"    mem[{i}] = 32'h{w:08x};" + (f"  // {t}" if t else "") for i, (w, t) in enumerate(code))
    text = open(os.path.join(d, "rv32_soc.v")).read().replace("    //PROGRAM", program)
    return text + copies("rv32_soc", n) + top(8 * n)


def crypto(n, top):
    return open(os.path.join(HERE, "tests", "bench", "rtl", "crypto_soc.v")).read() + copies("crypto_soc", n) + top(8 * n)


def copies(name, n):
    return """
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  parameter N = %d;
  wire [31:0] out [0:N-1];
  genvar i;
  generate for (i = 0; i < N; i = i + 1) begin : soc
    %s u(.clk(clk), .rst(rst), .sel(sel), .q(out[i]));
  end endgenerate
  assign q = out[sel[31:3] %% N];
endmodule
""" % (n, name)


# ---- the generated design -------------------------------------------------------------------------------
class Block:
    """A module of its own: in_valid, in_data (IW bits) -> out_valid, out_data (OW bits), and a word of status."""

    def __init__(self, name, r, iw, ow):
        self.name, self.r, self.iw, self.ow = name, r, iw, ow
        self.decl, self.body, self.status = [], [], []

    def wrap(self):
        p = [f"module {self.name}(input clk, input rst, input in_valid, input [{self.iw - 1}:0] in_data,",
             f"    output reg out_valid, output reg [{self.ow - 1}:0] out_data, output reg [31:0] status);"]
        return "\n".join(p + ["  " + x for x in self.decl] + ["  " + x for x in self.body] + ["endmodule", ""])


def cut(r, name, w, n):
    """n bits of a signal of w bits."""
    if n > w:
        k = (n + w - 1) // w
        return f"{{{', '.join([name] * k)}}}" if k * w == n else f"{{{', '.join([f'{name}[{n - (k - 1) * w - 1}:0]'] + [name] * (k - 1))}}}"
    lo = r.randrange(0, w - n + 1)
    return f"{name}[{lo + n - 1}:{lo}]"


def expr(r, names, w, depth):
    """A random expression of w bits over signals (name, width)."""
    if depth == 0 or r.random() < 0.12:
        if r.random() < 0.15:
            return f"{w}'h{r.getrandbits(w):x}"
        n, nw = r.choice(names)
        return cut(r, n, nw, w)
    a, b = expr(r, names, w, depth - 1), expr(r, names, w, depth - 1)
    k = r.random()
    if k < 0.50:
        return f"({a} {r.choice(['+', '-', '&', '|', '^', '^', '+'])} {b})"
    if k < 0.72:
        return f"({cond(r, names, 1)} ? {a} : {b})"
    if k < 0.80:
        return f"(~{a})"
    if k < 0.88 and w >= 4:
        s = r.randrange(1, w)
        return f"(({a} {r.choice(['<<', '>>'])} {s}) ^ {b})"
    if k < 0.93 and 4 <= w <= 64:
        n, nw = r.choice(names)
        s = min(nw, max(2, w.bit_length() - 1))
        return f"({a} {r.choice(['<<', '>>'])} {cut(r, n, nw, s)})"
    return f"({a} ^ {b})"


def cond(r, names, depth):
    k = r.random()
    if depth and k < 0.35:
        return f"({cond(r, names, depth - 1)} {r.choice(['&&', '||'])} {cond(r, names, depth - 1)})"
    n, nw = r.choice(names)
    if k < 0.6 or nw < 4:
        return cut(r, n, nw, 1)
    w = r.randrange(3, min(nw, 17))
    a = cut(r, n, nw, w)
    if k < 0.8:
        return f"({a} {r.choice(['==', '!=', '<', '>='])} {w}'d{r.getrandbits(w)})"
    if k < 0.9:
        m, mw = r.choice(names)
        return f"({a} {r.choice(['==', '<', '>'])} {cut(r, m, mw, w)})"
    return f"({r.choice(['|', '&', '^'])}{a})"


def pipeline(b):
    """Stages of random arithmetic and logic, each with an enable."""
    r, stages = b.r, b.r.randrange(2, 6)
    names, v = [("in_data", b.iw)], "in_valid"
    seq, rst = [], []
    for s in range(stages):
        new = []
        for i in range(r.randrange(2, 7)):
            w = r.choice([4, 8, 12, 16, 16, 24, 32, 32, 32, 48, 64])
            b.decl.append(f"reg [{w - 1}:0] s{s}_{i};")
            wn = f"w{s}_{i}"
            b.decl.append(f"wire [{w - 1}:0] {wn} = {expr(r, names, w, r.randrange(2, 5))};")
            seq.append((v, f"s{s}_{i} <= {wn};"))
            rst.append(f"s{s}_{i} <= {w}'h{r.getrandbits(w):x};")
            new.append((f"s{s}_{i}", w))
        b.decl.append(f"reg v{s};")
        seq.append((None, f"v{s} <= {v};"))
        rst.append(f"v{s} <= 1'b0;")
        v, names = f"v{s}", new + (names[:2] if r.random() < 0.3 else [])
    b.body += ["always @(posedge clk)", "  if (rst) begin"] + ["    " + x for x in rst] + ["    out_valid <= 1'b0; out_data <= 0; status <= 0;", "  end else begin"]
    b.body += [f"    {'if (' + c + ') ' if c else ''}{x}" for c, x in seq]
    b.body += [f"    out_valid <= {v};", f"    if ({v}) begin", f"      out_data <= {expr(r, names, b.ow, 2) if b.ow <= 64 else wide(r, names, b.ow)};",
               f"      status <= {{status[30:0], status[31]}} ^ {expr(r, names, 32, 1)};", "    end", "  end"]


def wide(r, names, w):
    parts, left = [], w
    while left:
        n = min(left, r.choice([16, 32, 32, 64]))
        parts.append(expr(r, names, n, 1))
        left -= n
    return "{" + ", ".join(parts) + "}"


def machine(b):
    """A state machine with counters and flags."""
    r, n = b.r, b.r.randrange(6, 28)
    bits = n.bit_length()
    regs = [(f"r{i}", r.choice([4, 8, 8, 16, 16, 32])) for i in range(r.randrange(3, 9))]
    b.decl.append(f"reg [{bits - 1}:0] state, next;")
    b.decl += [f"reg [{w - 1}:0] {x};" for x, w in regs]
    names = regs + [("in_data", b.iw)]
    b.body += ["always @* begin", "  next = state;", "  case (state)"]
    acts = []
    for s in range(n):
        t = [r.randrange(n) for _ in range(3)]
        go = "in_valid" if r.random() < 0.4 else cond(r, names, 1)
        b.body.append(f"    {bits}'d{s}: if ({go}) next = {bits}'d{t[0]}; else if ({cond(r, names, 0)}) next = {bits}'d{t[1]};" + (f" else next = {bits}'d{(s + 1) % n};" if r.random() < 0.7 else ""))
        acts.append([f"{x} <= {expr(r, names, w, 2)};" for x, w in r.sample(regs, r.randrange(0, min(4, len(regs)) + 1))])
    b.body += [f"    default: next = {bits}'d0;", "  endcase", "end", "always @(posedge clk)", "  if (rst) begin", f"    state <= {bits}'d0;"]
    b.body += [f"    {x} <= {w}'h{r.getrandbits(w):x};" for x, w in regs] + ["    out_valid <= 1'b0; out_data <= 0; status <= 0;", "  end else begin", "    state <= next;", "    case (state)"]
    for s, a in enumerate(acts):
        if a:
            b.body.append(f"      {bits}'d{s}: begin " + " ".join(a) + " end")
    out = r.randrange(n)
    b.body += ["      default: ;", "    endcase", f"    out_valid <= state == {bits}'d{out} || state == {bits}'d{(out + 3) % n};",
               f"    if (state == {bits}'d{out}) out_data <= {wide(r, names, b.ow)};", f"    if (state != next) status <= status + {{{expr(r, regs, 32, 1)}}};", "  end"]


def memory(b):
    """A memory written by the input and read by a walker, with a parity of what it read."""
    r, a, w = b.r, b.r.choice([4, 5, 6, 8, 10]), b.r.choice([8, 16, 24, 32, 32, 64])
    b.decl += [f"reg [{w - 1}:0] mem [0:{(1 << a) - 1}];", f"reg [{a - 1}:0] wp, rp;", f"reg [{w - 1}:0] rd;", "reg rv;", "integer i;", f"initial for (i = 0; i < {1 << a}; i = i + 1) mem[i] = {w}'d0;",
               f"wire [{a - 1}:0] at = {cut(r, 'in_data', b.iw, a)};"]
    names = [("rd", w), ("in_data", b.iw), ("wp", a)]
    b.body += ["always @(posedge clk)", "  if (rst) begin wp <= 0; rp <= 0; rd <= 0; rv <= 1'b0; out_valid <= 1'b0; out_data <= 0; status <= 0; end", "  else begin",
               f"    if (in_valid) begin mem[{'at ^ wp' if r.random() < 0.5 else 'wp'}] <= {cut(r, 'in_data', b.iw, w)}; wp <= wp + 1'b1; end",
               f"    rv <= {'rp != wp' if r.random() < 0.5 else 'in_valid'};", "    if (rp != wp) begin rd <= mem[rp]; rp <= rp + 1'b1; end", "    out_valid <= rv;",
               "    if (rv) begin", f"      out_data <= {wide(r, names, b.ow)};", "      status <= status + {31'd0, ^rd};", "    end", "  end"]


def bus(b):
    """A wide bus: masks, rotation by lanes, a select, a running exclusive or."""
    r, w = b.r, b.r.choice([128, 256, 256, 512])
    b.decl += [f"reg [{w - 1}:0] a, x;", "reg v1, v2;", f"wire [{w - 1}:0] wide_in = {cut(r, 'in_data', b.iw, w)};", f"wire [{w - 1}:0] m = {{{w // 32}{{a[31:0]}}}};",
               f"wire [{w - 1}:0] rot = {{a[{w // 2 - 1}:0], a[{w - 1}:{w // 2}]}};", f"wire [{(w // 32).bit_length() - 2}:0] lane = a[{(w // 32).bit_length() - 2}:0];"]
    k = r.randrange(3)
    f = ["(rot & m) ^ x", f"a + {{x[{w - 33}:0], x[{w - 1}:{w - 32}]}}", "(a & x) | (rot & ~x)"][k]
    b.body += ["always @(posedge clk)", f"  if (rst) begin a <= {w}'d{r.randrange(1 << 30)}; x <= {w}'d{r.randrange(1 << 30)}; v1 <= 1'b0; v2 <= 1'b0; out_valid <= 1'b0; out_data <= 0; status <= 0; end", "  else begin",
               "    v1 <= in_valid;", "    v2 <= v1;", "    if (in_valid) a <= wide_in ^ {a[0], a[" + str(w - 1) + ":1]};", f"    if (v1) x <= {f};", "    out_valid <= v2;", "    if (v2) begin",
               f"      out_data <= {cut(r, 'x', w, b.ow)};", "      status <= status ^ x[{lane, 5'd0} +: 32];", "    end", "  end"]


def network(b):
    """Priority encoder, decoder, population count, a crossbar: a cone of logic behind a register."""
    r, n = b.r, b.r.choice([8, 16, 32])
    bits = n.bit_length() - 1
    w = max(8, min(32, b.iw // n))
    b.decl += [f"reg [{n * w - 1}:0] held;", f"reg [{n - 1}:0] want;", f"reg [{bits - 1}:0] first;", f"reg [{bits}:0] count;", "reg found;", f"reg [{w - 1}:0] pick;", "reg hv;", "integer i;"]
    b.body += ["always @* begin", "  first = 0; found = 1'b0; count = 0;", f"  for (i = {n - 1}; i >= 0; i = i - 1) begin", "    if (want[i]) begin first = i; found = 1'b1; end", "    count = count + want[i];", "  end",
               f"  pick = held[first * {w} +: {w}];", "end", "always @(posedge clk)", "  if (rst) begin held <= 0; want <= 0; hv <= 1'b0; out_valid <= 1'b0; out_data <= 0; status <= 0; end", "  else begin",
               f"    hv <= in_valid;", f"    if (in_valid) begin held <= {cut(r, 'in_data', b.iw, n * w)}; want <= want | {cut(r, 'in_data', b.iw, n)}; end", "    else if (found) want[first] <= 1'b0;",
               "    out_valid <= found;", "    if (found) begin", f"      out_data <= {wide(r, [('pick', w), ('count', bits + 1), ('held', n * w)], b.ow)};", "      status <= status + {24'd0, pick[7:0]} + count;", "    end", "  end"]


def lfsr(b):
    """A CRC of the input, a word a cycle."""
    r, w, n = b.r, b.r.choice([16, 32, 32]), b.r.choice([8, 16, 32])
    b.decl += [f"reg [{w - 1}:0] c;", f"wire [{n - 1}:0] din = {cut(r, 'in_data', b.iw, n)};", "integer i;", f"reg [{w - 1}:0] nx;"]
    b.body += ["always @* begin", "  nx = c;", f"  for (i = 0; i < {n}; i = i + 1) nx = {{nx[{w - 2}:0], 1'b0}} ^ ({{{w}{{nx[{w - 1}] ^ din[i]}}}} & {w}'h{r.getrandbits(w) | 1:x});", "end", "always @(posedge clk)",
               f"  if (rst) begin c <= {{{w}{{1'b1}}}}; out_valid <= 1'b0; out_data <= 0; status <= 0; end", "  else begin", "    out_valid <= in_valid;", "    if (in_valid) begin", "      c <= nx;",
               f"      out_data <= {wide(r, [('c', w), ('nx', w), ('in_data', b.iw)], b.ow)};", "      status <= status ^ nx;", "    end", "  end"]


def mix(seed, blocks, top):
    r = random.Random(seed)
    kinds = [pipeline] * 5 + [machine] * 4 + [memory] * 2 + [bus] + [network] + [lfsr]
    mods, inst, status = [], [], []
    outs = [("src", 64, "src_v", "clk")]   # signal, width, valid, clock
    clocks = ["clk", "clk", "clk", "clk_b", "clk_c"]
    for i in range(blocks):
        clock = r.choice(clocks) if i else "clk"
        fan = r.sample(outs[-8:], min(len(outs[-8:]), r.randrange(1, 4)))
        iw, ow = sum(w for _, w, _, _ in fan), r.choice([8, 16, 32, 32, 32, 48, 64, 64, 128])
        b = Block(f"block{i}", r, iw, ow)
        kinds[r.randrange(len(kinds))](b)
        mods.append(b.wrap())
        valid = r.choice([" & ", " | ", " ^ "]).join(v for _, _, v, _ in fan[:2])
        gate = f" & beat[{r.randrange(16)}]" if r.random() < 0.6 else ""
        inst.append(f"  wire v{i}; wire [{ow - 1}:0] d{i}; wire [31:0] st{i};\n  block{i} b{i}(.clk({clock}), .rst(rst_{clock}), .in_valid(({valid}){gate}), .in_data({{{', '.join(s for s, _, _, _ in fan)}}}), .out_valid(v{i}), .out_data(d{i}), .status(st{i}));")
        outs.append((f"d{i}", ow, f"v{i}", clock))
        status.append(f"st{i}")
    text = "\n".join(mods) + f"""
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  // two more clocks, a half and a third of the first, that move at its other edge: no races;
  // they start after some cycles (whether time 0 has an edge depends on the bench)
  reg clk_b, clk_c;
  reg [1:0] third;
  reg [3:0] hold;
  initial begin clk_b = 1'b0; clk_c = 1'b0; third = 2'd0; hold = 4'd0; end
  always @(negedge clk) if (hold[3:2] != 2'd0) begin
    clk_b <= ~clk_b;
    third <= third == 2'd2 ? 2'd0 : third + 2'd1;
    clk_c <= third == 2'd0;
  end
  always @(posedge clk) if (rst) hold <= 4'd0; else if (hold != 4'd15) hold <= hold + 4'd1;
  wire rst_clk = rst | hold != 4'd15, rst_clk_b = rst_clk, rst_clk_c = rst_clk;
  reg [63:0] src;
  reg src_v;
  reg [15:0] beat;
  always @(posedge clk)
    if (rst) begin src <= 64'h0123456789abcdef; src_v <= 1'b0; beat <= 16'h1; end
    else begin
      src <= {{src[62:0], src[63] ^ src[62] ^ src[60] ^ src[59]}};
      src_v <= src[5:3] == 3'd1;
      beat <= {{beat[14:0], beat[15]}} ^ {{12'd0, src[3:0]}};
    end
""" + "\n".join(inst)
    for level in range(20):   # the words of status, a tree of selects
        if len(status) == 1:
            break
        nxt = []
        for i in range(0, len(status), 4):
            g = status[i:i + 4] + [status[i]] * (4 - len(status[i:i + 4]))
            text += f"\n  wire [31:0] m{level}_{i // 4} = sel[{2 * level + 1}:{2 * level}] == 2'd0 ? {g[0]} : sel[{2 * level + 1}:{2 * level}] == 2'd1 ? {g[1]} : sel[{2 * level + 1}:{2 * level}] == 2'd2 ? {g[2]} : {g[3]};"
            nxt.append(f"m{level}_{i // 4}")
        status = nxt
    text += f"\n  assign q = {status[0]};\nendmodule\n"
    return text + top(blocks)


def library(name):
    """A module beside this one (python3 -I does not look there)."""
    if name not in sys.modules:
        spec = importlib.util.spec_from_file_location(name, os.path.join(os.path.dirname(os.path.abspath(__file__)), name + ".py"))
        sys.modules[name] = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(sys.modules[name])
    return sys.modules[name]


def source(spec):
    """The text of a design, and how many words its checksum reads."""
    part = spec.split(":")
    kind, cycles, words = part[0], part[-1] if part[-1] == "n" else int(part[-1]), []
    style, kind = split_style(kind)

    def top(n):
        words.append(n)
        return bench(style, cycles, n)

    if kind == "rv32" and len(part) in (2, 3):
        return rv32(int(part[1]) if len(part) == 3 else 1, top), words[0]
    if kind == "crypto" and len(part) in (2, 3):
        return crypto(int(part[1]) if len(part) == 3 else 1, top), words[0]
    if kind == "mix" and len(part) == 4:
        return mix(int(part[1]), int(part[2]), top), words[0]
    u = library("digital_untuned")
    if kind in u.KINDS:
        text, n = u.source([kind] + part[1:-1], sys.modules[__name__])
        return text + bench(style, cycles, n, True), n
    raise SystemExit(__doc__)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.stdout.write(source(sys.argv[1])[0])
