#!/usr/bin/env python3
"""Random expressions at the edges of their operations: the compiled kernels must give the interpreter's bits.

    tools/kernel_fuzz.py --vamsc-test build-dev/vamsc-test [--seeds 1..20] [--count N] [--keep DIR] [-- vamsc options]

A seed is one Verilog-A module. Its reals and integers hold infinities, NaN, -0, huge and tiny numbers and the ends of
the 32-bit range, each once decided by the card (a parameter) and once by the bias. Each expression is printed with
%.17g, beside its derivatives by two potentials, and contributed to a node of its own, so that its value, sign of zero
and tangents are compared by `vamsc-test --kernel-vs-machine` (eval_point bit for bit, eval_nodes within rounding).
Exit status 1 and the report when something differs.
"""
import argparse, os, random, subprocess, sys, tempfile

REALS = ["0.0", "-0.0", "1.0", "-1.0", "2.0", "0.5", "-0.5", "0.3", "-0.3", "1e308", "-1e308", "1e-300", "-1e-300", "3e9", "-3e9", "1e19",
         "-1e19", "710.0", "-746.0", "2147483647.4", "2147483647.5", "-2147483648.5", "1.5", "2.5", "-2.5", "inf", "-inf", "nan"]
INTEGERS = ["0", "1", "-1", "2", "3", "-7", "31", "32", "33", "63", "64", "-32", "2147483647", "-2147483647-1", "65536", "46341", "1431655765"]
UNARY = ["sin", "cos", "tan", "tanh", "atan", "exp", "limexp", "ln", "log", "sqrt", "abs", "sinh", "cosh", "asin", "acos", "asinh", "acosh", "atanh",
         "floor", "ceil", "ln1p", "expm1"]
BINARY = ["pow", "min", "max", "hypot", "atan2"]


class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.real_values = [self.r.choice(REALS) for _ in range(8)]
        self.integer_values = [self.r.choice(INTEGERS) for _ in range(8)]

    def real_leaf(self):
        k = self.r.random()
        if k < 0.75: return "x%d" % self.r.randrange(8)
        if k < 0.85: return self.r.choice(["V(p)", "V(q)", "V(p, q)"])
        return self.r.choice(["$abstime", "$temperature"])

    def factor(self, depth):   # an operand, or a literal: not of a function, whose domain the compiler checks
        return self.r.choice(["1.0", "2.0", "(-1.0)", "0.5", "3.0", "1e10"]) if self.r.random() < 0.2 else self.real(depth)

    def integer_leaf(self):
        return "i%d" % self.r.randrange(8) if self.r.random() < 0.8 else self.r.choice(["0", "1", "3", "(-2)", "7", "32", "2147483647"])

    def truth(self, depth):
        if self.r.random() < 0.15: return self.r.choice(["(0.6 > 0.5)", "(1 == 2)"])   # a branch on a constant
        k = self.r.random()
        op = self.r.choice(["<", "<=", ">", ">=", "==", "!="])
        if k < 0.5: return "(%s %s %s)" % (self.real(depth - 1), op, self.real(depth - 1))
        if k < 0.75: return "(%s %s %s)" % (self.integer(depth - 1), op, self.integer(depth - 1))
        if k < 0.9: return "(%s %s %s)" % (self.integer(depth - 1), self.r.choice(["&&", "||"]), self.integer(depth - 1))
        return "(!%s)" % self.integer(depth - 1)

    def real(self, depth):
        if depth <= 0: return self.real_leaf()
        k = self.r.random()
        if k < 0.40: return "(%s %s %s)" % (self.real(depth - 1), self.r.choice(["+", "-", "*", "/", "*", "/", "%", "**"]), self.factor(depth - 1))
        if k < 0.45: return "(-%s)" % self.real(depth - 1)
        if k < 0.70: return "%s(%s)" % (self.r.choice(UNARY), self.real(depth - 1))
        if k < 0.82: return "%s(%s, %s)" % (self.r.choice(BINARY), self.real(depth - 1), self.real(depth - 1))
        if k < 0.92: return "(%s ? %s : %s)" % (self.truth(depth - 1), self.real(depth - 1), self.real(depth - 1))
        return "(1.0 * %s + 0.0 * V(p))" % self.integer(depth - 1)   # (no constant: the compiler checks the domain of a function of one)

    def integer(self, depth):
        if depth <= 0: return self.integer_leaf()
        k = self.r.random()
        if k < 0.45:
            op = self.r.choice(["+", "-", "*", "&", "|", "^", "~^"])
            return "(%s %s %s)" % (self.integer(depth - 1), op, self.integer(depth - 1))
        if k < 0.55: return "(%s %s %s)" % (self.integer(depth - 1), self.r.choice(["/", "%", "**"]), self.integer(depth - 1))
        if k < 0.65: return "(%s %s %s)" % (self.integer(depth - 1), self.r.choice(["<<", ">>"]), self.integer(depth - 1))
        if k < 0.75: return "(%s%s)" % (self.r.choice("-~"), self.integer(depth - 1))
        if k < 0.85: return self.truth(depth - 1)
        if k < 0.90: return "$rtoi(%s)" % self.real(depth - 1)
        if k < 0.93: return "abs(%s)" % self.integer(depth - 1)
        if k < 0.96: return "%s(%s, %s)" % (self.r.choice(["min", "max"]), self.integer(depth - 1), self.integer(depth - 1))
        return "(%s ? %s : %s)" % (self.truth(depth - 1), self.integer(depth - 1), self.integer(depth - 1))


def of_real(k, text, bias):
    """The assignment that gives real k its value: the bias decides it (V(p) is 0 at the first point), or the card."""
    v = "V(%s)" % "pq"[k % 2] if bias else "zero"
    if text.endswith("inf"): return "x%d = %sexp(800.0 + %s);" % (k, "-" if text[0] == "-" else "", v)
    if text == "nan": return "x%d = exp(800.0 + %s) - exp(900.0 + %s);" % (k, v, v)
    if text == "-0.0": return "x%d = -abs(%s);" % (k, v)
    return "x%d = %s + %s;" % (k, text, v)


def statements(g, k):
    """What expression k is for: printed, and contributed to node k."""
    kind, real, integer = g.r.random(), g.real, g.integer
    print_y = '$strobe("%d %%.17g", y);' % k
    reciprocal = '$strobe("%d i %%d", n); r = 1.0 / n; $strobe("%d r %%.17g", r);' % (k, k)   # shows the sign of a zero
    flow = "I(n%d) <+ y;" % k
    if kind < 0.25: return ["n = %s; %s y = V(p) * n;" % (integer(3), reciprocal), flow]
    if kind < 0.33: return ["n = %s; %s a[n & 3] = %s; y = a[n];" % (real(1), reciprocal, real(1)), flow]
    if kind < 0.43: return ["if (%s) y = %s; else y = %s; %s" % (g.truth(1), real(2), real(1), print_y), flow]
    if kind < 0.51: return ["y = %s; for (n = 0; n < %d; n = n + 1) if (%s) y = %s; else y = 0.5 * y + %s; %s"
                            % (real(1), g.r.randrange(5), g.truth(1), real(1), real(0), print_y), flow]
    if kind < 0.56: return ["y = held%d + %s; held%d = %s;" % (k % 2, real(1), k % 2, real(1)), flow]
    if kind < 0.66: return ["y = %s;" % real(1), "I(n%d) <+ %s * ddt(y) + %s;" % (k, g.r.choice(["1e-9", "V(q)", "(x1 > 1.0 ? 2e-6 : 1e-6)"]), real(0))]
    if kind < 0.72: return ["y = %s;" % real(1), "V(n%d) <+ y + 1e-6 * I(n%d);" % (k, k)]
    return ["y = %s; %s" % (real(g.r.choice([1, 1, 2, 3])), print_y), flow]


def module(seed, count):
    g = Gen(seed)
    nodes = ["n%d" % k for k in range(count)]
    lines = [of_real(k, g.real_values[k], k < 5) for k in range(8)]
    for k, text in enumerate(g.integer_values):
        lines.append("i%d = V(p) > 1e9 ? 5 : %s;" % (k, text) if k < 5 else "i%d = one * (%s);" % (k, text))
    for k in range(count):
        lines += statements(g, k)
    return """//! solve
`include "disciplines.vams"
module fuzz(p, q);
  inout p, q;
  electrical p, q;
  electrical %s;
  parameter real zero = 0.0;
  parameter integer one = 1;
  real x0, x1, x2, x3, x4, x5, x6, x7, y, r, a[0:3], held0, held1;
  integer i0, i1, i2, i3, i4, i5, i6, i7, n;
  analog begin
    %s
  end
endmodule
""" % (", ".join(nodes), "\n    ".join(lines))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vamsc-test", required=True)
    ap.add_argument("--seeds", default="1..20", help="A..B")
    ap.add_argument("--count", type=int, default=12, help="expressions of a seed")
    ap.add_argument("--keep", metavar="DIR", help="leave the sources of failures there")
    ap.add_argument("options", nargs="*", help="of the compiler, after --")
    args = ap.parse_args()
    first, last = map(int, args.seeds.split(".."))
    differ = 0
    stdlib = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "stdlib")
    with tempfile.TemporaryDirectory(prefix="vamsc-kernel-fuzz-") as scratch:
        for seed in range(first, last + 1):
            path = os.path.join(args.keep or scratch, "k%d.va" % seed)
            with open(path, "w") as f: f.write(module(seed, args.count))
            q = subprocess.run([args.vamsc_test, "--kernel-vs-machine", "-I", stdlib, "-w", *args.options, path], capture_output=True, text=True, timeout=600)
            if q.returncode == 0 or "error[VA0402]" in q.stdout + q.stderr:   # a constant division by zero is an error
                os.remove(path)
                continue
            differ += 1
            print("seed %d: %s" % (seed, (q.stdout + q.stderr)[:3000]))
    print("%d modules of %d expressions: %d differ" % (last - first + 1, args.count, differ))
    return 1 if differ else 0


if __name__ == "__main__":
    sys.exit(main())
