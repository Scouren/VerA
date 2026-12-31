#!/usr/bin/env python3
"""Random integer expressions: analog and digital code must give the same values.

    tools/expression_fuzz.py --vera build/vera [--wide] [--seeds 1..20] [--count N] [--keep DIR] [-j N]

A seed is one Verilog design (`initial`) and one Verilog-A module with the same expressions over the same
integers, up to 32 bits wide. Of each: its value assigned to an integer, its value as a real, whether it is true,
and what %d shows. The Verilog-A module has each expression twice: computed from variables, and as the value of
parameters computed from parameters. So the sizing rules of IEEE 1364-2005 5.4 and 5.5 are checked against two
implementations of them (src/elab/bind.cpp, src/sema/integers.cpp), and compile time against run time.

With --wide the operands are literals and concatenations of 1 to 200 bits, and %h and the value of a parameter of
130 bits are compared as well.

Where the analog language differs, the Verilog text says so: in arithmetic the result of a comparison is an integer,
0 or 1 (LRM 4.2.1, 4.2.5), written `((a < b) ? 1 : 0)` there. Beyond 32 bits analog code extends the value of a
32-bit operand (LRM 4.2.9): not compared.
Exit status 1 and the expressions when something differs.
"""
import concurrent.futures, os, random, re, subprocess, sys, tempfile

import fuzz_common

VALUES = {"a": -7, "b": 13, "c": -2147483648, "d": 1000003}
COMPARISONS = ["<", "<=", ">", ">=", "==", "!="]


class Gen:
    """An expression is a pair: its Verilog-A text, its Verilog text."""

    def __init__(self, seed):
        self.r = random.Random(seed)
        self.bit = {}   # of the Verilog text of an expression of truths: the same as one bit

    def literal(self):
        w = self.r.choice([1, 3, 4, 8, 8, 16, 31, 32])
        v = self.r.choice([0, 1, (1 << w) - 1, 1 << (w - 1), self.r.randrange(1 << w)])
        return "%d'%s%x" % (w, "sh" if self.r.random() < 0.35 else "h", v)

    def leaf(self):
        k = self.r.random()
        if k < 0.45: t = self.literal()
        elif k < 0.75: t = self.r.choice(list(VALUES))
        elif k < 0.95: t = str(self.r.choice([0, 1, 2, 5, 31, 32, 200, 2147483647]))
        else: t = "(-%d)" % self.r.choice([1, 3, 2147483647])
        return t, t

    def divisor(self):   # never 0, which is x in Verilog and an error in Verilog-A
        while True:
            t = self.r.choice([self.literal(), "3", "(-3)", "7", "b", "a"])
            if "'" not in t or int(t.split("h")[1], 16) != 0: return t, t

    def truth(self, op, x, y):
        one = "(%s %s %s)" % (x[1], op, y[1])
        self.bit["(%s ? 1 : 0)" % one] = one
        return "(%s %s %s)" % (x[0], op, y[0]), "(%s ? 1 : 0)" % one

    def operand(self, depth):   # of a comparison: another comparison is one unsigned bit there (1364 5.5.1)
        x = self.expr(depth)
        return x[0], self.bit.get(x[1], x[1])

    def binary(self, op, x, y):
        both = tuple("(%s %s %s)" % (l, op, r) for l, r in zip(x, y))
        if op in "&|^" and x[1] in self.bit and y[1] in self.bit:
            self.bit[both[1]] = "(%s %s %s)" % (self.bit[x[1]], op, self.bit[y[1]])
        return both

    def expr(self, depth):
        if depth <= 0: return self.leaf()
        sub = lambda: self.expr(depth - 1 - (self.r.random() < 0.3))
        k = self.r.random()
        if k < 0.36: return self.binary(self.r.choice(["+", "-", "*", "&", "|", "^", "~^"]), sub(), sub())
        if k < 0.40:
            power = self.r.choice(["2", "3", "4'd9", "2'sh1"])
            return self.binary("**", sub(), (power, power))
        if k < 0.50: return self.binary(self.r.choice("/%"), sub(), self.divisor())
        if k < 0.59:
            op, x = self.r.choice("-~"), sub()
            return "(%s%s)" % (op, x[0]), "(%s%s)" % (op, x[1])
        if k < 0.62:
            x = sub()
            self.bit["((!%s) ? 1 : 0)" % x[1]] = "(!%s)" % x[1]
            return "(!%s)" % x[0], "((!%s) ? 1 : 0)" % x[1]
        if k < 0.75:
            deeper = depth - 1
            return self.truth(self.r.choice(COMPARISONS), self.operand(deeper), self.operand(deeper))
        if k < 0.80: return self.truth(self.r.choice(["&&", "||"]), sub(), sub())
        if k < 0.90:
            count = self.r.choice(["1", "3", "4'd9", "31", "32", "b"])
            return self.binary(self.r.choice(["<<", ">>"]), sub(), (count, count))
        c, x, y = sub(), sub(), sub()
        both = tuple("(%s ? %s : %s)" % t for t in zip(c, x, y))
        if x[1] in self.bit and y[1] in self.bit:
            self.bit[both[1]] = "(%s ? %s : %s)" % (c[1], self.bit[x[1]], self.bit[y[1]])
        return both


class WideGen(Gen):
    """Operands that are no 32-bit operations: those are not widened in analog code (LRM 4.2.9)."""

    def literal(self):
        w = self.r.choice([1, 3, 8, 16, 31, 33, 40, 63, 64, 65, 72, 96, 100, 127, 128, 129, 160, 200])
        v = self.r.choice([0, 1, (1 << w) - 1, 1 << (w - 1), self.r.randrange(1 << w), self.r.randrange(1 << w)])
        return "%d'%s%x" % (w, "sh" if self.r.random() < 0.4 else "h", v)

    def leaf(self):
        k = self.r.random()
        if k < 0.5: return (self.literal(),) * 2
        if k < 0.6: return ("{%d{%s}}" % (self.r.choice([2, 3, 5]), self.r.choice("abcd")),) * 2
        parts = [self.r.choice(["a", "b", "c", "d", self.literal()]) for _ in range(self.r.choice([2, 3, 4]))]
        return ("{%s}" % ", ".join(parts),) * 2

    def divisor(self):
        while True:
            t = self.r.choice([self.literal(), "{a, b, d}", "{b, d}", "40'd1000003"])
            if "'" not in t or not re.fullmatch(r"\d+'s?h0+", t): return t, t

    def expr(self, depth):
        if depth <= 0: return self.leaf()
        sub = lambda: self.expr(depth - 1 - (self.r.random() < 0.3))
        k = self.r.random()
        if k < 0.40: return self.binary(self.r.choice(["+", "-", "*", "&", "|", "^", "~^"]), sub(), sub())
        if k < 0.44: return self.binary("**", sub(), (self.r.choice(["2", "3", "9", "4'd9", "2'sh1", "70'd5"]),) * 2)
        if k < 0.58: return self.binary(self.r.choice("/%"), sub(), self.divisor())
        if k < 0.68:
            op, x = self.r.choice("-~"), sub()
            return "(%s%s)" % (op, x[0]), "(%s%s)" % (op, x[1])
        if k < 0.84:
            count = self.r.choice(["1", "3", "31", "32", "33", "64", "95", "130", "b", "72'd65", "72'h100000000000000001"])
            return self.binary(self.r.choice(["<<", ">>"]), sub(), (count, count))
        x, y = self.operand(depth - 1), self.operand(depth - 1)
        op = self.r.choice(COMPARISONS)
        c, p, q = tuple("(%s %s %s)" % (l, op, r) for l, r in zip(x, y)), sub(), sub()
        return tuple("(%s ? %s : %s)" % t for t in zip(c, p, q))


def sources(exprs, wide=False):
    set_up = " ".join("%s = %d;" % kv for kv in VALUES.items())
    decl = "integer a, b, c, d, i; real x;"
    # What %d shows of a comparison is one bit wide in both, but the Verilog text of it here is not one.
    line = lambda k, e, show, task: ('i = %s; x = %s; %s("%d i=%%0d x=%%.17g t=%%0d", i, x, (%s) ? 1 : 0);' % (e, e, task, k, e)
                                     + (' %s("s%d [%%d]", %s);' % (task, k, e) if show else "")
                                     + (' %s("h%d %%h %%b", %s, %s);' % (task, k, e, e) if wide else ""))
    shown = [" ? 1 : 0)" not in v for _, v in exprs]
    if wide: decl += " reg [129:0] w;"
    as_wide = lambda k, v: ' w = %s; $display("w%d %%h", w);' % (v, k) if wide else ""
    verilog = "module m;\n%s\ninitial begin %s\n%s\nend endmodule\n" % (
        decl, set_up, "\n".join(line(k, v, shown[k], "$display") + as_wide(k, v) for k, (_, v) in enumerate(exprs)))
    decl = decl.replace(" reg [129:0] w;", "")
    of_params = lambda e: re.sub(r"(?<![\w'])([abcd])(?!\w)", r"p\1", e)
    params = " ".join("parameter integer p%s = %d;" % kv for kv in VALUES.items()) + "\n" + "\n".join(
        "parameter integer i%d = %s; parameter real x%d = %s; parameter integer t%d = (%s) ? 1 : 0;"
        % (k, of_params(e), k, of_params(e), k, of_params(e)) for k, (e, _) in enumerate(exprs))
    if wide:
        params += "\n" + "\n".join("parameter [129:0] w%d = %s;" % (k, of_params(e)) for k, (e, _) in enumerate(exprs))
    analog = ('//! solve\n//! print none\n`include "disciplines.vams"\nmodule m(p); inout p; electrical p;\n%s\n%s\nanalog begin %s\n%s\n%s\n'
              'V(p) <+ 0.0; end endmodule\n') % (
        params, decl, set_up, "\n".join(line(k, e, shown[k], "$strobe") for k, (e, _) in enumerate(exprs)),
        "\n".join('$strobe("p%d i=%%0d x=%%.17g t=%%0d", i%d, x%d, t%d);' % (k, k, k, k)
                  + (' $strobe("w%d %%h", w%d);' % (k, k) if wide else "") for k in range(len(exprs))))
    return verilog, analog


def run(vera, path):
    q = subprocess.run([vera, "-w", path, "--run"], capture_output=True, text=True, timeout=300)
    rows = dict(l.split(" ", 1) for l in q.stdout.splitlines() if re.match(r"[pshw]?\d+ ", l))
    return rows, q.stderr


def one(job):
    args, seed = job
    g = (WideGen if args.wide else Gen)(seed)
    exprs = [g.expr(g.r.choice([1, 2, 2, 3])) for _ in range(args.count)]
    with tempfile.TemporaryDirectory(prefix="vera-expr-") as scratch:
        where = args.keep or scratch
        paths = [os.path.join(where, "e%d%s" % (seed, ext)) for ext in (".v", ".va")]
        for path, text in zip(paths, sources(exprs, args.wide)):
            with open(path, "w") as f: f.write(text)
        (digital, err_v), (analog, err_a) = [run(args.vera, path) for path in paths]
    out = []
    for what, rows, err in ("Verilog", digital, err_v), ("Verilog-A", analog, err_a):
        if len(rows) < len(exprs): out.append("seed %d: the %s source did not run: %s" % (seed, what, err[:400]))
    for k, (e, _) in enumerate(exprs if not out else []):
        want = digital["%d" % k]
        got = [("Verilog-A", analog.get("%d" % k), want), ("its parameter", analog.get("p%d" % k), want),
               ("shown", analog.get("s%d" % k), digital.get("s%d" % k)), ("%h", analog.get("h%d" % k), digital.get("h%d" % k)),
               ("130 bits", analog.get("w%d" % k), digital.get("w%d" % k))]
        for what, have, expected in got:
            if have != expected: out.append("seed %d: %s\n    Verilog %s\n    %s %s" % (seed, e, expected, what, have))
    return out


def main():
    ap = fuzz_common.fuzz_options(__doc__)
    ap.add_argument("--count", type=int, default=40, help="expressions of a seed")
    ap.add_argument("--wide", action="store_true", help="operands of up to 200 bits")
    ap.add_argument("-j", type=int, default=1)
    args = ap.parse_args()
    args.vera = os.path.abspath(args.vera)
    if args.keep: os.makedirs(args.keep, exist_ok=True)
    differ = 0
    with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
        for found in pool.map(one, [(args, s) for s in args.seeds]):
            differ += len(found)
            if found: print("\n".join(found))
    print("%d expressions, analog and digital: %d differ" % (len(args.seeds) * args.count, differ))
    return 1 if differ else 0


if __name__ == "__main__":
    sys.exit(main())
