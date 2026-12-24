#!/usr/bin/env python3
"""A small four-state evaluator of Verilog expressions and statements, and programs for it.

The rules are written from IEEE 1364-2005 clause 5 (tables 5-6 to 5-22), 6 and 9, not from vamsc: a
value is a list of the characters 0 1 x z, least significant first, and every operator works on
that list. tools/digital_fuzz.py --exprs compares `vamsc --run` and the compiled program with it.

An expression is a tuple: ("lit", width, signed, bits, text) | ("var", name) | ("bit", name, e) |
("part", name, hi, lo) | ("ips", name, e, dir, width) | ("un", op, e) | ("bin", op, a, b) |
("cond", c, a, b) | ("cat", [e...]) | ("rep", n, [e...]) | ("sgn", signed, e) | ("call", f, [e...]).
"""
import random

K = "01"


def num(bits, signed=False):
    """The integer a known vector stands for; None with an x or z in it."""
    if any(c not in K for c in bits):
        return None
    v = sum(1 << i for i, c in enumerate(bits) if c == "1")
    return v - (1 << len(bits)) if signed and bits and bits[-1] == "1" else v


def vec(v, w):
    return [K[v >> i & 1] for i in range(w)]


def ext(bits, w, signed):
    if len(bits) >= w:
        return list(bits[:w])
    return list(bits) + [(bits[-1] if signed else "0")] * (w - len(bits))


def b01(x):
    return "x" if x is None else K[int(bool(x))]


def truth(bits):
    """5.1.9: 1 with any 1 bit, 0 with only 0 bits, else x."""
    return "1" if "1" in bits else "x" if any(c in "xz" for c in bits) else "0"


def and1(a, b):
    return "0" if a == "0" or b == "0" else "1" if a == "1" and b == "1" else "x"


def or1(a, b):
    return "1" if a == "1" or b == "1" else "0" if a == "0" and b == "0" else "x"


def xor1(a, b):
    return "x" if a not in K or b not in K else K[a != b]


def not1(a):
    return {"0": "1", "1": "0"}.get(a, "x")


class Var:
    def __init__(self, name, msb, lsb, signed=False, words=None, kind="reg"):
        self.name, self.msb, self.lsb, self.signed, self.words, self.kind = name, msb, lsb, signed, words, kind
        self.w = abs(msb - lsb) + 1

    def pos(self, i):
        """The offset of index i from the least significant bit; outside 0..w-1 when out of range."""
        return i - self.lsb if self.msb >= self.lsb else self.lsb - i

    def decl(self, kind=None):
        k = kind or self.kind
        if k == "integer":
            return f"integer {self.name}"
        s = " signed" if self.signed else ""
        d = f" [{self.words[0]}:{self.words[1]}]" if self.words else ""
        return f"{k}{s} [{self.msb}:{self.lsb}] {self.name}{d}"


class Env:
    def __init__(self, vars):
        self.vars = {v.name: v for v in vars}
        self.val = {}
        self.funcs = {}
        self.forced = {}           # what `force` holds at a value (9.3.2)
        self.nba = None            # a clocked block: what its non-blocking assignments will write
        for v in vars:
            self.val[v.name] = {i: ["x"] * v.w for i in range(min(v.words), max(v.words) + 1)} if v.words else ["x"] * v.w

    # ---- 5.4.1, 5.5.1: the size and the sign of an expression by itself
    def size(self, e):
        k = e[0]
        if k == "lit":
            return e[1]
        if k == "var":
            return self.vars[e[1]].w
        if k in ("bit", ):
            return 1
        if k == "word":
            return self.vars[e[1]].w
        if k == "part":
            v = self.vars[e[1]]
            return abs(v.pos(e[2]) - v.pos(e[3])) + 1
        if k == "ips":
            return e[4]
        if k == "un":
            return self.size(e[2]) if e[1] in ("+", "-", "~") else 1
        if k == "bin":
            if e[1] in ("==", "!=", "===", "!==", "<", "<=", ">", ">=", "&&", "||"):
                return 1
            if e[1] in ("<<", ">>", "<<<", ">>>", "**"):
                return self.size(e[2])
            return max(self.size(e[2]), self.size(e[3]))
        if k == "cond":
            return max(self.size(e[2]), self.size(e[3]))
        if k == "cat":
            return sum(self.size(x) for x in e[1])
        if k == "rep":
            return e[1] * sum(self.size(x) for x in e[2])
        if k == "sgn":
            return self.size(e[2])
        if k == "call":
            return self.funcs[e[1]].ret.w
        raise ValueError(k)

    def signed(self, e):
        k = e[0]
        if k == "lit":
            return e[2]
        if k in ("var", "word"):
            return self.vars[e[1]].signed
        if k == "un":
            return self.signed(e[2]) if e[1] in ("+", "-", "~") else False
        if k == "bin":
            if e[1] in ("==", "!=", "===", "!==", "<", "<=", ">", ">=", "&&", "||"):
                return False
            if e[1] in ("<<", ">>", "<<<", ">>>", "**"):
                return self.signed(e[2])       # the right operand is self-determined
            return self.signed(e[2]) and self.signed(e[3])
        if k == "cond":
            return self.signed(e[2]) and self.signed(e[3])
        if k == "sgn":
            return e[1]
        if k == "call":
            return self.funcs[e[1]].ret.signed
        return False                            # selects and concatenations

    def self_(self, e):
        return self.ev(e, self.size(e), self.signed(e))

    def index(self, e):
        return num(self.self_(e), self.signed(e))

    # ---- the value of e in a context of w bits and sign s (5.4.2, 5.5.2)
    def ev(self, e, w, s):
        k = e[0]
        if k == "lit":
            if e[4].startswith("'") and e[3][-1] in "xz":     # 3.5.1: an unsized x or z fills the context
                return ext(e[3], w, True)
            return ext(e[3], w, s)
        if k == "var":
            return ext(self.val[e[1]], w, s)
        if k == "word":
            v, i = self.vars[e[1]], self.index(e[2])
            return ext(self.val[e[1]].get(i, ["x"] * v.w), w, s)
        if k in ("bit", "part", "ips"):
            return ext(self.select(e), w, s)
        if k == "un":
            op, a = e[1], e[2]
            if op in ("+", "-", "~"):
                x = self.ev(a, w, s)
                if op == "~":
                    return [not1(c) for c in x]
                n = num(x)
                if op == "+":
                    return x
                return ["x"] * w if n is None else vec(-n, w)
            x = self.self_(a)
            if op == "!":
                return ext([not1(truth(x))], w, False)
            r = x[0]
            if r == "z":
                r = "x"
            f = {"&": and1, "|": or1, "^": xor1}[op.strip("~")]
            for c in x[1:]:
                r = f(r, c)
            return ext([not1(r) if len(op) == 2 else r], w, False)
        if k == "bin":
            return self.binary(e, w, s)
        if k == "cond":
            c = truth(self.self_(e[1]))
            if c == "1":
                return self.ev(e[2], w, s)
            if c == "0":
                return self.ev(e[3], w, s)
            return [a if a == b and a in K else "x" for a, b in zip(self.ev(e[2], w, s), self.ev(e[3], w, s))]
        if k == "cat":
            return ext(sum((self.self_(x) for x in reversed(e[1])), []), w, s)
        if k == "rep":
            return ext(sum((self.self_(x) for x in reversed(e[2])), []) * e[1], w, s)
        if k == "sgn":
            return ext(self.self_(e[2]), w, s)
        if k == "call":
            return ext(self.call(e), w, s)
        raise ValueError(k)

    def select(self, e):
        v = self.vars[e[1]]
        bits = self.val[e[1]]
        rng = self.offsets(e, v)
        return ["x"] * self.size(e) if rng is None else [bits[p] if 0 <= p < v.w else "x" for p in rng]

    def offsets(self, e, v):
        """The bit offsets a select names, least significant first; None with an x or z index."""
        if e[0] == "part":
            lo = v.pos(e[3])
            return range(lo, lo + self.size(e))
        i = self.index(e[2])
        if i is None:
            return None
        if e[0] == "bit":
            return [v.pos(i)]
        n = e[4]
        ends = (i, i + n - 1) if e[3] == "+:" else (i - n + 1, i)
        lo = min(v.pos(ends[0]), v.pos(ends[1]))
        return range(lo, lo + n)

    def binary(self, e, w, s):
        op, a, b = e[1], e[2], e[3]
        if op in ("&&", "||"):
            r = (and1 if op == "&&" else or1)(truth(self.self_(a)), truth(self.self_(b)))
            return ext([r], w, False)
        if op in ("==", "!=", "===", "!==", "<", "<=", ">", ">="):
            n = max(self.size(a), self.size(b))
            t = self.signed(a) and self.signed(b)
            x, y = self.ev(a, n, t), self.ev(b, n, t)
            if op in ("===", "!=="):
                r = K[(x == y) == (op == "===")]
            elif op in ("==", "!="):
                if any(p in K and q in K and p != q for p, q in zip(x, y)):
                    r = "0"
                elif any(p not in K or q not in K for p, q in zip(x, y)):
                    r = "x"
                else:
                    r = "1"
                if op == "!=":
                    r = not1(r)
            else:
                p, q = num(x, t), num(y, t)
                r = b01(None if p is None or q is None else {"<": p < q, "<=": p <= q, ">": p > q, ">=": p >= q}[op])
            return ext([r], w, False)
        if op in ("<<", ">>", "<<<", ">>>"):
            x, n = self.ev(a, w, s), num(self.self_(b))       # 5.1.12: the count is unsigned
            if n is None:
                return ["x"] * w
            n = min(n, w)
            if op in ("<<", "<<<"):
                return ["0"] * n + x[: w - n]
            return x[n:] + [x[-1] if op == ">>>" and s else "0"] * n
        if op == "**":
            x, y = num(self.ev(a, w, s), s), num(self.self_(b), self.signed(b))
            if x is None or y is None:
                return ["x"] * w
            if y < 0:                                         # Table 5-6
                if x == 0:
                    return ["x"] * w
                return vec({1: 1, -1: 1 if y % 2 == 0 else -1}.get(x, 0), w)
            return vec(pow(x, y, 1 << w), w)
        x, y = self.ev(a, w, s), self.ev(b, w, s)
        if op in ("&", "|", "^"):
            return [{"&": and1, "|": or1, "^": xor1}[op](p, q) for p, q in zip(x, y)]
        if op in ("~^", "^~"):
            return [not1(xor1(p, q)) for p, q in zip(x, y)]
        p, q = num(x, s), num(y, s)
        if p is None or q is None:
            return ["x"] * w
        if op == "+":
            return vec(p + q, w)
        if op == "-":
            return vec(p - q, w)
        if op == "*":
            return vec(p * q, w)
        if q == 0:
            return ["x"] * w
        quot = abs(p) // abs(q) * (1 if (p < 0) == (q < 0) else -1)     # truncates towards zero
        return vec(quot if op == "/" else p - quot * q, w)

    def assigned(self, e, w):
        """The right side of an assignment to w bits: the larger size, the expression's own sign."""
        return self.ev(e, max(w, self.size(e)), self.signed(e))[:w]

    # ---- functions and statements
    def call(self, e):
        f = self.funcs[e[1]]
        env = Env(f.args + f.locals + [f.ret])
        env.funcs = self.funcs
        for a, x in zip(f.args, e[2]):
            env.val[a.name] = self.assigned(x, a.w)
        env.run(f.body)
        return env.val[f.ret.name]

    def lsize(self, l):
        return sum(self.lsize(x) for x in l[1]) if l[0] == "cat" else self.size(l)

    def places(self, l):
        """(variable, word or None, offsets), least significant first: every index is read before any write."""
        if l[0] == "cat":
            return sum((self.places(x) for x in reversed(l[1])), [])
        v = self.vars[l[1]]
        if l[0] == "var":
            return [(l[1], None, range(v.w))]
        if l[0] == "word":
            i = self.index(l[2])
            return [(l[1], i if i in self.val[l[1]] else None, range(v.w) if i in self.val[l[1]] else [-1] * v.w)]
        rng = self.offsets(l, v)
        return [(l[1], None, [-1] * self.size(l) if rng is None else rng)]

    def store(self, l, bits):
        self.write(self.places(l), bits)

    def write(self, places, bits):
        at = 0
        for name, word, rng in places:
            if name in self.forced:
                at += len(rng)
                continue
            old = self.val[name]
            old = old if word is None else old[word]
            for p, c in zip(rng, bits[at:]):
                if 0 <= p < self.vars[name].w:
                    old[p] = c
            at += len(rng)

    def run(self, body):
        for s in body:
            k = s[0]
            if k == "=":
                self.store(s[1], self.assigned(s[2], self.lsize(s[1])))
            elif k == "<=":
                self.nba.append((self.places(s[1]), self.assigned(s[2], self.lsize(s[1]))))
            elif k == "if":
                self.run(s[2] if truth(self.self_(s[1])) == "1" else s[3])
            elif k == "case":
                self.run(self.arm(s))
            elif k == "for":
                for i in range(s[2]):
                    self.val[s[1]] = vec(i, 32)
                    self.run(s[3])
                self.val[s[1]] = vec(s[2], 32)
            elif k == "repeat":
                n = num(self.self_(s[1]), self.signed(s[1]))
                for _ in range(max(0, n or 0)):
                    self.run(s[2])

    def arm(self, s):
        es = [s[2]] + [x for xs, _ in s[3] for x in xs]
        w, t = max(map(self.size, es)), all(map(self.signed, es))
        wild = {"case": "", "casez": "z", "casex": "xz"}[s[1]]
        v = self.ev(s[2], w, t)
        for xs, body in s[3]:
            for x in xs:
                if all(p == q or p in wild or q in wild for p, q in zip(v, self.ev(x, w, t))):
                    return body
        return s[4]


class Func:
    def __init__(self, name, ret, args, locals, body, auto):
        self.name, self.ret, self.args, self.locals, self.body, self.auto = name, ret, args, locals, body, auto


# ---- the source text
def text(e):
    k = e[0]
    if k == "lit":
        return e[4]
    if k == "var":
        return e[1]
    if k in ("bit", "word"):
        return f"{e[1]}[{text(e[2])}]"
    if k == "part":
        return f"{e[1]}[{e[2]}:{e[3]}]"
    if k == "ips":
        return f"{e[1]}[{text(e[2])} {e[3]} {e[4]}]"
    if k == "un":
        return f"({e[1]} {text(e[2])})"
    if k == "bin":
        return f"({text(e[2])} {e[1]} {text(e[3])})"
    if k == "cond":
        return f"({text(e[1])} ? {text(e[2])} : {text(e[3])})"
    if k == "cat":
        return "{" + ", ".join(map(text, e[1])) + "}"
    if k == "rep":
        return "{" + str(e[1]) + "{" + ", ".join(map(text, e[2])) + "}}"
    if k == "sgn":
        return f"${'signed' if e[1] else 'unsigned'}({text(e[2])})"
    if k == "call":
        return f"{e[1]}({', '.join(map(text, e[2]))})"
    raise ValueError(k)


def stmts(body, pad, asg=""):      # asg: the delay of the non-blocking assignments
    out = []
    for s in body:
        k = s[0]
        if k == "=":
            out.append(f"{pad}{text(s[1])} = {text(s[2])};")
        elif k == "<=":
            out.append(f"{pad}{text(s[1])} <= {asg}{text(s[2])};")
        elif k == "if":
            out.append(f"{pad}if ({text(s[1])}) begin")
            out += stmts(s[2], pad + "  ", asg)
            out.append(f"{pad}end else begin")
            out += stmts(s[3], pad + "  ", asg)
            out.append(f"{pad}end")
        elif k == "case":
            out.append(f"{pad}{s[1]} ({text(s[2])})")
            for xs, b in s[3]:
                out.append(f"{pad}  {', '.join(map(text, xs))}: begin")
                out += stmts(b, pad + "    ", asg)
                out.append(f"{pad}  end")
            out.append(f"{pad}  default: begin")
            out += stmts(s[4], pad + "    ", asg)
            out.append(f"{pad}  end")
            out.append(f"{pad}endcase")
        elif k == "for":
            out.append(f"{pad}for ({s[1]} = 0; {s[1]} < {s[2]}; {s[1]} = {s[1]} + 1) begin")
            out += stmts(s[3], pad + "  ", asg)
            out.append(f"{pad}end")
        elif k == "repeat":
            out.append(f"{pad}repeat ({text(s[1])}) begin")
            out += stmts(s[2], pad + "  ", asg)
            out.append(f"{pad}end")
    return out


def bits_text(b):
    return "".join(reversed(b))


# ---- 17.1.1: %b %o %h %d of a value
def fmt(b, base, signed, minimal):
    if base == "b":
        t = bits_text(b)
        return (t.lstrip("0") or "0") if minimal else t
    if base in "oh":
        n, t = {"o": 3, "h": 4}[base], ""
        for i in range(0, len(b), n):
            d = b[i:i + n]
            if all(c in K for c in d):
                t = "0123456789abcdef"[num(d)] + t
            elif all(c == "x" for c in d):
                t = "x" + t
            elif all(c == "z" for c in d):
                t = "z" + t
            else:
                t = ("X" if "x" in d else "Z") + t
        return (t.lstrip("0") or "0") if minimal else t
    w = len(b)
    room = len(str((1 << w) - 1)) if not signed else len(str(1 << (w - 1))) + 1
    v = num(b, signed)
    if v is not None:
        t = str(v)
    else:
        t = "x" if all(c == "x" for c in b) else "z" if all(c == "z" for c in b) else "X" if "x" in b else "Z"
    return t if minimal else t.rjust(room)


# ---- random programs
class Gen:
    def __init__(self, seed):
        self.r = random.Random(seed)
        self.funcs = []

    def width(self):
        return self.r.choice([1, 1, 2, 3, 4, 5, 7, 8, 8, 9, 13, 16, 17, 31, 32, 33, 40, 63, 64, 65, 80, 100, 128, 130, 200])

    def bits(self, w, xz=0.35):
        q = self.r.random()
        if q > xz:
            z = self.r.random()
            if z < 0.12:
                return vec(0, w)
            if z < 0.22:
                return vec(-1, w)
            if z < 0.4:
                return vec(self.r.randrange(-4, 5), w)
            return vec(self.r.getrandbits(w), w)
        if q < 0.03:
            return [self.r.choice("xz")] * w
        p = self.r.choice([0.05, 0.3, 0.8])
        return [self.r.choice("xz") if self.r.random() < p else self.r.choice(K) for _ in range(w)]

    def var(self, name, mem=False, kind="reg"):
        w = self.width()
        lsb = self.r.choice([0, 0, 0, 0, 1, 5, -3, -w])
        msb = lsb + w - 1
        if self.r.random() < 0.25:
            msb, lsb = lsb, msb
        words = None
        if mem:
            lo = self.r.choice([0, 0, 1, -2])
            words = (lo, lo + self.r.choice([1, 3, 4, 7]))
            if self.r.random() < 0.3:
                words = words[::-1]
        return Var(name, msb, lsb, self.r.random() < 0.45, words, kind)

    def lit(self, w=None):
        r = self.r
        if r.random() < 0.3:
            v = r.choice([0, 1, 2, 3, 7, 10, 31, 255, 65536, 2147483647])
            return ("lit", 32, True, vec(v, 32), str(v))
        w = w or self.width()
        if r.random() < 0.12:                      # unsized, based
            s = r.random() < 0.5
            b = self.bits(r.randrange(1, 33))
            n = len(b)
            full = ext(b, 32, False) if b[-1] in K else ext(b, 32, True)
            return ("lit", 32, s, full, "'" + ("s" if s else "") + "b" + bits_text(b)) if n else None
        s = r.random() < 0.45
        b = self.bits(w)
        cs, sg = r.choice("bB"), "s" if s else ""
        q = r.random()
        if q < 0.25 and num(b) is not None:
            return ("lit", w, s, b, f"{w}'{sg}d{num(b)}")
        if q < 0.55 and num(b) is not None:
            return ("lit", w, s, b, f"{w}'{sg}h{num(b):x}")
        k = r.randrange(1, w + 1)                  # a short literal: padded with 0, or with a leading x or z
        if r.random() < 0.3:
            return ("lit", w, s, ext(b[:k], w, b[k - 1] in "xz"), f"{w}'{sg}{cs}{bits_text(b[:k])}")
        return ("lit", w, s, b, f"{w}'{sg}{cs}{bits_text(b)}")

    def index(self, v, env, d):
        r = self.r
        lo, hi = (min(v.words), max(v.words)) if v.words else (min(v.msb, v.lsb), max(v.msb, v.lsb))
        if r.random() < 0.55:
            i = r.randrange(lo - 2, hi + 3)
            t = ("lit", 32, True, vec(abs(i), 32), str(abs(i)))
            return ("un", "-", t) if i < 0 else t
        return self.expr(env, min(d, 1), narrow=True)

    def leaf(self, env, narrow=False):
        r = self.r
        if r.random() < 0.25 or not env:
            return self.lit(r.randrange(1, 9) if narrow else None)
        v = r.choice([v for v in env if v.w <= 9 and not v.words] or env) if narrow else r.choice(env)
        if v.words:
            return ("word", v.name, self.index(v, env, 0))
        if v.kind != "integer" and r.random() < 0.35 or (narrow and v.w > 12):
            return self.select(v, env)
        return ("var", v.name)

    def select(self, v, env, d=0):
        r = self.r
        q = r.random()
        if q < 0.4:
            return ("bit", v.name, self.index(v, env, d))
        if q < 0.65:
            a, b = r.randrange(v.w), r.randrange(v.w)
            a, b = max(a, b), min(a, b)
            if r.random() < 0.12:
                a += r.randrange(1, 4)             # partly outside
            up = v.msb >= v.lsb
            return ("part", v.name, v.lsb + a if up else v.lsb - a, v.lsb + b if up else v.lsb - b)
        return ("ips", v.name, self.index(v, env, d), r.choice(["+:", "-:"]), r.randrange(1, min(v.w, 40) + 1))

    def expr(self, env, d, narrow=False):
        r = self.r
        if d <= 0 or r.random() < 0.1:
            return self.leaf(env, narrow)
        q = r.random()
        if q < 0.14:
            return ("un", r.choice(["+", "-", "-", "~", "~", "!", "&", "|", "^", "~&", "~|", "~^", "^~"]), self.expr(env, d - 1, narrow))
        if q < 0.66:
            op = r.choice(["+", "+", "-", "-", "*", "/", "%", "&", "|", "^", "~^", "^~", "==", "!=", "===", "!==", "<", "<=", ">", ">=", "&&", "||",
                           "<<", ">>", "<<<", ">>>", ">>>", "**"])
            right = op in ("<<", ">>", "<<<", ">>>", "**") and r.random() < 0.9
            return ("bin", op, self.expr(env, d - 1, narrow), self.expr(env, d - 1 if not right else min(d - 1, 1), narrow or right))
        if q < 0.78:
            return ("cond", self.expr(env, d - 1, narrow), self.expr(env, d - 1, narrow), self.expr(env, d - 1, narrow))
        if q < 0.86:
            return ("cat", [self.sized(env, d - 1, narrow) for _ in range(r.randrange(1, 4))])
        if q < 0.9:
            return ("rep", r.randrange(1, 4), [self.sized(env, d - 1, narrow) for _ in range(r.randrange(1, 3))])
        if q < 0.96 or not self.funcs:
            return ("sgn", r.random() < 0.6, self.expr(env, d - 1, narrow))
        f = r.choice(self.funcs)
        return ("call", f.name, [self.expr(env, d - 1) for _ in f.args])

    def sized(self, env, d, narrow):
        """5.1.14: no unsized constant in a concatenation (an expression over one is allowed by its size)."""
        def unsized(e):
            if e[0] == "lit":
                return "'" not in e[4] or e[4].startswith("'")
            if e[0] == "un":
                return e[1] in "+-~" and unsized(e[2])
            if e[0] == "bin":
                return unsized(e[2]) or unsized(e[3])
            if e[0] == "cond":
                return unsized(e[2]) or unsized(e[3])
            return e[0] == "sgn" and unsized(e[2])
        for _ in range(20):
            e = self.expr(env, d, narrow)
            if not unsized(e):
                return e
        return ("lit", 1, False, ["1"], "1'b1")

    def lvalue(self, outs, env, d=1):
        r = self.r
        if d and r.random() < 0.18:
            return ("cat", [self.lvalue(outs, env, 0) for _ in range(r.randrange(2, 4))])
        v = r.choice(outs)
        if v.words:
            return ("word", v.name, self.index(v, env, 0))
        return self.select(v, env) if v.kind != "integer" and r.random() < 0.4 else ("var", v.name)

    def block(self, outs, env, n, depth, loop=()):
        r, out = self.r, []
        for _ in range(n):
            q = r.random()
            if depth <= 0 or q < 0.6:
                out.append(("=", self.lvalue(outs, env), self.expr(env, r.choice([1, 2, 3]))))
            elif q < 0.75:
                out.append(("if", self.expr(env, 2), self.block(outs, env, 2, depth - 1, loop), self.block(outs, env, 1, depth - 1, loop)))
            elif q < 0.92:
                kind = r.choice(["case", "casez", "casex"])
                sel = self.expr(env, 1, narrow=r.random() < 0.8)
                arms = [([self.expr(env, r.choice([0, 0, 1]), narrow=True) for _ in range(r.choice([1, 1, 2]))], self.block(outs, env, 1, depth - 1, loop))
                        for _ in range(r.randrange(1, 5))]
                out.append(("case", kind, sel, arms, self.block(outs, env, 1, depth - 1, loop)))
            elif q < 0.96 and loop:
                out.append(("for", loop[0], r.randrange(1, 5), self.block(outs, env, 2, depth - 1, loop[1:])))
            else:
                n = r.randrange(1, 4)
                b = self.bits(n)                       # x and z: no turn (9.6)
                out.append(("repeat", ("lit", n, False, b, f"{n}'b{bits_text(b)}"), self.block(outs, env, 1, depth - 1, loop)))
        return out

    def func(self, i):
        args = [self.var(f"a{j}") for j in range(self.r.randrange(1, 4))]
        loc = [self.var(f"l{j}") for j in range(2)] + [Var("fi", 31, 0, True, None, "integer")]
        ret = self.var(f"f{i}")
        body = self.block(loc[:2] + [ret], args + loc + [ret], 3, 1, ("fi",))
        body.append(("=", ("var", ret.name), self.expr(args + loc[:2], 2)))
        return Func(f"f{i}", ret, args, loc, body, True)


def program(seed, stimuli=6, exprs=10):
    """A design and the transcript the standard gives it."""
    g = Gen(seed)
    r = g.r
    funcs = []
    for i in range(r.randrange(0, 3)):
        g.funcs = list(funcs)
        funcs.append(g.func(i))
    g.funcs = funcs
    ins = [g.var(f"i{j}") for j in range(5)] + [Var("n0", 31, 0, True, None, "integer")]
    mem = [g.var("m0", mem=True)]
    regs = [g.var(f"r{j}") for j in range(4)] + [Var("k0", 31, 0, True, None, "integer")]
    loops = [Var("li", 31, 0, True, None, "integer"), Var("lj", 31, 0, True, None, "integer")]
    env = ins + mem
    es = [(g.expr(env, r.choice([1, 2, 3, 4])), g.var(f"w{j}", kind="wire")) for j in range(exprs)]
    # static functions keep their locals between calls: only automatic ones are generated
    body = [("=", ("var", v.name), g.expr(ins, 1)) for v in regs]
    body += g.block(regs + mem, env + regs + loops, 7, 2, ("li", "lj"))
    consts = [(e, v) for e, v in es if not mentions(e, "m0")]
    o = ["module t;", "  integer tick, seen;"]    # tick: an expression without a variable has no @* event
    for v in ins + mem + regs + loops:
        o.append(f"  {v.decl()};")
    for e, v in es:
        o.append(f"  {v.decl('wire')} = {text(e)};")
        o.append(f"  {v.decl('reg').replace(v.name, v.name + 'c')}; always @* begin seen = tick; {v.name}c = {text(e)}; end")
        o.append(f"  {v.decl('reg').replace(v.name, v.name + 'n')}; reg [8*250:1] {v.name}s;")
    for f in funcs:
        o.append(f"  function automatic{' signed' if f.ret.signed else ''} [{f.ret.msb}:{f.ret.lsb}] {f.name};")
        o += [f"    input {a.decl()[4:] if a.kind == 'reg' else a.decl()};" for a in f.args]
        o += [f"    {a.decl()};" for a in f.locals]
        o += ["    begin"] + stmts(f.body, "      ") + ["    end", "  endfunction"]
    model = Env(ins + mem + regs + loops + [v for _, v in es])
    model.funcs = {f.name: f for f in funcs}
    want = []
    o.append("  initial begin")
    first = None
    for n in range(stimuli):
        for v in ins:
            b = g.bits(v.w, 0.0 if n % 3 == 1 else 0.35)
            model.val[v.name] = b
            o.append(f"    {v.name} = {v.w}'b{bits_text(b)};")
        for v in mem:
            for i in model.val[v.name]:
                b = g.bits(v.w, 0.15)
                model.val[v.name][i] = b
                o.append(f"    {v.name}[{i}] = {v.w}'b{bits_text(b)};")
        if n == 0:
            first = {v.name: model.val[v.name] for v in ins}
        o.append(f"    tick = {n}; #1;")
        for j, (e, v) in enumerate(es):
            got = model.assigned(e, v.w)
            own = model.self_(e)
            base = r.choice("bohd")
            z = r.choice(["", "0"])
            # one wire, one always @*, one non-blocking assignment, and the expression by itself in a task
            o.append(f"    {v.name}n <= {text(e)}; #0; $display(\"{n}.{j} %b %b %b %{z}{base}\", {v.name}, {v.name}c, {v.name}n === {v.name}n, {text(e)});")
            want.append(f"{n}.{j} {bits_text(got)} {bits_text(got)} 1 {fmt(own, base, model.signed(e), z == '0')}")
        o.append("    #1;")
        o.append("    $display(\"" + " ".join("%b" for _ in es) + "\", " + ", ".join(v.name + "n" for _, v in es) + ");")
        want.append(" ".join(bits_text(model.assigned(e, v.w)) for e, v in es))
        o += stmts(body, "    ")
        model.run(body)
        for v in regs:
            o.append(f"    $display(\"{n} {v.name} %b\", {v.name});")
            want.append(f"{n} {v.name} {bits_text(model.val[v.name])}")
        for v in mem:
            for i in model.val[v.name]:
                o.append(f"    $display(\"{n} {v.name}[{i}] %b\", {v.name}[{i}]);")
                want.append(f"{n} {v.name}[{i}] {bits_text(model.val[v.name][i])}")
    o += ["  end", "  c u();", "endmodule"]
    # the same expressions with constants for the inputs: the compile-time evaluator
    o.append("module c;")
    for v in ins:
        if v.kind == "integer":
            o.append(f"  localparam integer {v.name} = 32'b{bits_text(first[v.name])};")
        else:
            o.append(f"  localparam{' signed' if v.signed else ''} [{v.msb}:{v.lsb}] {v.name} = {v.w}'b{bits_text(first[v.name])};")
    for f in funcs:
        o.append(f"  function automatic{' signed' if f.ret.signed else ''} [{f.ret.msb}:{f.ret.lsb}] {f.name};")
        o += [f"    input {a.decl()[4:] if a.kind == 'reg' else a.decl()};" for a in f.args]
        o += [f"    {a.decl()};" for a in f.locals]
        o += ["    begin"] + stmts(f.body, "      ") + ["    end", "  endfunction"]
    model.val.update(first)
    late = []
    for e, v in consts:
        s = " signed" if v.signed else ""
        o.append(f"  localparam{s} [{v.msb}:{v.lsb}] {v.name} = {text(e)};")
        o.append(f"  localparam {v.name}q = {text(e)};")
        late.append(f"{v.name} {bits_text(model.assigned(e, v.w))} {bits_text(model.self_(e))}")
    o.append("  initial begin #1000;")
    for e, v in consts:
        o.append(f"    $display(\"{v.name} %b %b\", {v.name}, {v.name}q);")
    o += ["  end", "endmodule", ""]
    return "\n".join(o), "\n".join(want + late) + "\n"


# ---- designs with clocks
def clocked(body):
    """The body with non-blocking assignments (a loop variable stays blocking)."""
    out = []
    for s in body:
        k = s[0]
        if k == "=":
            out.append(("<=", s[1], s[2]))
        elif k == "if":
            out.append(("if", s[1], clocked(s[2]), clocked(s[3])))
        elif k == "case":
            out.append(("case", s[1], s[2], [(xs, clocked(b)) for xs, b in s[3]], clocked(s[4])))
        elif k == "for":
            out.append(("for", s[1], s[2], clocked(s[3])))
        elif k == "repeat":
            out.append(("repeat", s[1], clocked(s[2])))
    return out


def edge(a, b):
    """Table 9-2: 1 a posedge, -1 a negedge, 0 neither."""
    a, b = a.replace("z", "x"), b.replace("z", "x")
    return 0 if a == b else 1 if a == "0" or b == "1" else -1


class Clocks:
    """A design of several clock domains without a race, and what the standard says it prints.

    Clocks and the test bench write with `=` at different times; registers are written with `<=`. A
    block on a clock that a register makes (`div`) reads registers, inputs and wires of its own
    domain only: other wires still settle when it runs (11.4.2 would leave the order open)."""

    def __init__(self, seed):
        g = self.g = Gen(seed)
        r = self.r = g.r
        g.width = lambda w=r.choice([[1, 2, 4, 8, 13, 16], [1, 1, 3, 8, 20, 32], [1, 8, 32, 40, 64], [1, 5, 33, 65, 80, 128, 150]]): r.choice(w)
        self.n = r.choice([1, 1, 2, 3, 5, 9, 17])
        self.ins = [Var("en", 0, 0), Var("d", 7, 0), Var("s", 15, 0, r.random() < 0.3)]
        self.seed = Var("seed", 15, 0)
        self.clocks = [("c0", 10), ("c1", r.choice([10, 20, 30])), ("c2", r.choice([20, 40]))][: r.randrange(1, 4)]
        doms = [(c, r.choice([1, 1, 1, -1])) for c, _ in self.clocks]
        self.gated = r.random() < 0.45
        self.div = r.random() < 0.45
        if self.gated:
            doms.append(("gck", r.choice([1, 1, -1])))
        if self.div:
            doms.append(("div", r.choice([1, -1])))
        if r.random() < 0.3:
            doms.append(("c0", -doms[0][1]))
        self.regs, self.blocks, self.wires = [], [], []
        by = []
        for i, (c, e) in enumerate(doms):
            mine = [g.var(f"r{i}{j}") for j in range(r.randrange(1, 4))]
            mem = [Var(f"m{i}", r.choice([0, 7, 15]), 0, False, (0, r.choice([3, 7, 15, 31])))] if r.random() < 0.3 else []
            by.append(mine + mem)
            self.regs += mine + mem
        fixed = self.ins + [self.seed]
        def wires(k, env, tag):
            out = []
            for _ in range(k):
                v = g.var(f"w{len(self.wires)}", kind="wire")
                self.wires.append((v, g.expr(env + out, r.choice([1, 2, 3])), r.random() < 0.3))
                out.append(v)
            return out
        dreg = [v for (c, _), vs in zip(doms, by) if c == "div" for v in vs]
        dw = wires(1, dreg + fixed, "div") if dreg else []
        aw = wires(r.randrange(1, 5), self.regs + fixed + dw, "all")
        self.loop = Var("li", 31, 0, True, None, "integer")
        for i, ((c, e), vs) in enumerate(zip(doms, by)):
            env = self.regs + fixed + (dw if c == "div" else aw + dw)
            tmp = [g.var(f"t{i}")] if r.random() < 0.35 else []
            body = [("=", ("var", v.name), g.expr(env, 2)) for v in tmp]
            work = clocked(g.block(vs, env + tmp, r.randrange(1, 4), 2, ("li",)))
            plain = [v for v in vs if not v.words]
            work += [("<=", ("var", v.name), g.expr(env + tmp, 2)) for v in plain if r.random() < 0.7]
            reset = None
            if r.random() < 0.85:                      # a reset: synchronous, or asynchronous of the same level
                reset = r.choice(["sync", "async", "async"])
                clear = [("<=", ("var", v.name), g.lit(v.w) if r.random() < 0.7 else ("var", "seed")) for v in plain]
                clear += [("for", "li", max(v.words) + 1, [("<=", ("word", v.name, ("var", "li")), ("var", "seed"))]) for v in vs if v.words]
                body = [("if", ("var", "rst"), clear, body + work)]
            else:
                body += work
            self.blocks.append((c, e, reset == "async", body, tmp, "#3 " if r.random() < 0.12 else ""))
        self.g_en = g.expr(self.regs + self.ins, 1, narrow=True) if self.gated else None
        self.real = r.random() < 0.15
        self.grips = r.random() < 0.15
        self.watch = r.choice(["", "", "strobe", "display", "monitor"])
        self.look = r.choice(["each", "some", "some", "end"])

    def cell(self):
        o = ["module cell_t(input c0, c1, c2, rst, input [0:0] en, input [7:0] d, input%s [15:0] s, input [15:0] seed);" % (" signed" if self.ins[2].signed else ""), "  integer li;"]
        o += [f"  {v.decl()};" for v in self.regs + [t for b in self.blocks for t in b[4]]]
        for v, e, proc in self.wires:
            if proc:
                o += [f"  {v.decl('reg')}; reg {v.name}s;", f"  always @* begin {v.name}s = rst; {v.name} = {text(e)}; end"]   # rst: it runs at least once
            else:
                o.append(f"  {v.decl('wire')} = {text(e)};")
        if self.gated:
            o += ["  reg g_en; wire gck = c0 & g_en;", f"  always @(negedge c0) if (rst) g_en <= 1; else g_en <= {text(self.g_en)};"]
        if self.div:
            o += ["  reg div;", "  always @(posedge c0 or posedge rst) if (rst) div <= 0; else div <= ~div;"]
        if self.real:
            o += ["  real ra; wire [15:0] wra = ra;", "  always @(posedge c0) if (rst) ra <= 0; else ra <= ra * 0.5 + d;"]
        for c, e, asyn, body, _, delay in self.blocks:
            o.append(f"  always @({'posedge' if e > 0 else 'negedge'} {c}{' or posedge rst' if asyn else ''}) begin")
            o += stmts(body, "    ", delay) + ["  end"]
        return o + ["endmodule"]

    def run(self):
        """The bench as text and the transcript, from a simulation of its own: time by time, blocks before updates."""
        r, g = self.r, self.g
        shown = self.regs + [v for v, _, _ in self.wires]
        clk = {c: "x" for c, _ in self.clocks}
        for c in ("c0", "c1", "c2"):
            clk.setdefault(c, "z")
        inst = []
        for i in range(self.n):
            e = Env(self.ins + [self.seed, Var("rst", 0, 0), Var("g_en", 0, 0), Var("div", 0, 0), self.loop] + self.regs + [v for v, _, _ in self.wires] + [t for b in self.blocks for t in b[4]])
            e.ra = 0.0
            e.val["seed"] = vec(0x1357 + i * 291, 16)
            inst.append(e)
        o, want, later = [], [], []

        def settle(e):
            for v, x, _ in self.wires:
                e.val[v.name] = list(e.forced[v.name]) if v.name in e.forced else e.assigned(x, v.w)

        def level(e, c):
            return e.val["div"][0] if c == "div" else and1(clk["c0"], e.val["g_en"][0]) if c == "gck" else clk[c]

        names = ["c0", "c1", "c2", "gck", "div"]

        def react(e, before, rst0, now):
            """Runs the blocks the edges since `before` wake, then their updates, until nothing moves."""
            while True:
                settle(e)
                after = {c: level(e, c) for c in names}
                rst1 = e.val["rst"][0]
                e.nba = []
                for c, dirn, asyn, body, _, delay in self.blocks:
                    if edge(before[c], after[c]) == dirn or asyn and edge(rst0, rst1) == 1:
                        k = len(e.nba)
                        e.run(body)
                        if delay:
                            later.append((now + 3, e, e.nba[k:]))
                            del e.nba[k:]
                if self.gated and edge(before["c0"], after["c0"]) == -1:
                    e.nba.append(([("g_en", None, range(1))], ["1"] if truth(e.val["rst"]) == "1" else self.gate_bit(e)))
                halve = self.real and edge(before["c0"], after["c0"]) == 1
                if halve:
                    ra = 0.0 if truth(e.val["rst"]) == "1" else e.ra * 0.5 + (num([c if c in K else "0" for c in e.val["d"]]) or 0)
                if self.div and (edge(before["c0"], after["c0"]) == 1 or edge(rst0, rst1) == 1):
                    e.nba.append(([("div", None, range(1))], ["0"] if truth(e.val["rst"]) == "1" else [not1(e.val["div"][0])]))
                before, rst0 = after, rst1
                if halve:
                    e.ra = ra
                if not e.nba:
                    return
                for places, bits in e.nba:
                    e.write(places, bits)

        def step(change, now):
            was = [({c: level(e, c) for c in names}, e.val["rst"][0]) for e in inst]
            change()
            for e, (b, rst0) in zip(inst, was):
                react(e, b, rst0, now)

        def flush(at):   # the updates delayed to `at`, after what is shown at bench time and before the next edge
            due = [x for x in later if x[0] == at]
            later[:] = [x for x in later if x[0] != at]
            for e in inst:
                b, r0 = {c: level(e, c) for c in names}, e.val["rst"][0]
                for places, bits in [w for x in due if x[1] is e for w in x[2]]:
                    e.write(places, bits)
                react(e, b, r0, at)

        steps = r.randrange(12, 45)
        o.append("  initial begin")
        inputs = ["en", "d", "s"]
        width = {"en": 1, "d": 8, "s": 16}
        for t in range(0, steps):
            now = t * 10 + 5
            writes = []
            if t == 0:
                writes = [("rst", ["1"]), ("en", ["0"]), ("d", vec(0, 8)), ("s", vec(1, 16))]
            elif t == 5:
                writes = [("rst", ["0"])]
            elif r.random() < 0.6:
                writes = [(n, g.bits(width[n], 0.04)) for n in inputs if r.random() < 0.6]
            elif r.random() < 0.08:
                writes = [("rst", [r.choice("0011x")])]
            pokes = []
            if t > 5 and r.random() < 0.12:                    # a hierarchical write in mid-cycle
                v = r.choice([v for v in self.regs if not v.words])
                pokes = [(r.randrange(self.n), v.name, g.bits(v.w, 0.1))]
            lone = writes == [("rst", ["x"])]                  # an edge that runs the work, not the clearing: with another write beside it that is a race (11.4.2)
            if lone:
                pokes = []
            o.append(f"    #{5 if t == 0 else 10};")
            o += [f"    {n} = {len(b)}'b{bits_text(b)};" for n, b in writes]
            o += [f"    u[{i}].c.{n} = {len(b)}'b{bits_text(b)};" for i, n, b in pokes]
            grip = None
            if self.grips and t > 5 and r.random() < 0.25 and not lone:     # force and release: a register keeps the value, a net does not
                i = r.randrange(self.n)
                if inst[i].forced:
                    grip = (i, r.choice(list(inst[i].forced)), None)
                    o.append(f"    release u[{i}].c.{grip[1]};")
                else:
                    v = r.choice([v for v in self.regs if not v.words] + [v for v, _, proc in self.wires if not proc])
                    grip = (i, v.name, g.bits(v.w, 0.1))
                    o.append(f"    force u[{i}].c.{v.name} = {v.w}'b{bits_text(grip[2])};")

            def bench():
                for e in inst:
                    for n, b in writes:
                        e.val[n] = list(b)
                for i, n, b in pokes:
                    if n not in inst[i].forced:
                        inst[i].val[n] = list(b)
                if grip and grip[2] is None:
                    del inst[grip[0]].forced[grip[1]]
                elif grip:
                    inst[grip[0]].forced[grip[1]] = inst[grip[0]].val[grip[1]] = list(grip[2])
            step(bench, now)
            if t and (self.look == "each" or self.look == "some" and r.random() < 0.2 or t == steps - 1):
                i = r.randrange(self.n)
                vs = [v for v in shown if not v.words]
                o.append(f"    #1 $display(\"{t} {i}" + " %b" * len(vs) + "\", " + ", ".join(f"u[{i}].c.{v.name}" for v in vs) + "); #1;")
                want.append(f"{t} {i} " + " ".join(bits_text(inst[i].val[v.name]) for v in vs))
                if self.real:
                    ra = inst[i].ra
                    o.append(f"    $display(\"%.6f %b\", u[{i}].c.ra, u[{i}].c.wra);")
                    want.append(f"{ra:.6f} {bits_text(vec(int(ra + 0.5), 16))}")
                for v in shown:
                    if v.words and t == steps - 1:
                        for k in inst[i].val[v.name]:
                            o.append(f"    $display(\"%b\", u[{i}].c.{v.name}[{k}]);")
                            want.append(bits_text(inst[i].val[v.name][k]))
            else:
                o.append("    #2;")
            o[-1] += f"  // {now + 2}"
            nxt = now + 5

            def tick():
                for c, half in self.clocks:
                    if nxt == 10:
                        clk[c] = "0"
                    elif nxt > 10 and (nxt - 10) % half == 0:
                        clk[c] = not1(clk[c])
            if t < steps - 1:
                flush(now + 3)
                if self.watch and nxt > 60:
                    self.seen(inst, clk, nxt, want, "before")
                step(tick, nxt)
                if self.watch and nxt > 60:
                    self.seen(inst, clk, nxt, want, "after")
                flush(nxt + 3)
        o += ["    $finish;", "  end"]
        # the waits above already used 2 of the 10 units
        body = "\n".join(o).replace("    #10;", "    #8;")
        return body, want

    def gate_bit(self, e):
        return e.assigned(self.g_en, 1)

    def seen(self, inst, clk, now, want, when):
        """A second process that looks at the registers at each edge of c0: before the updates, or at the end of the step."""
        e, vs = inst[-1], [v for v in self.regs if not v.words]
        line = f"w {now} " + " ".join(bits_text(e.val[v.name]) for v in vs)
        if self.watch == "display" and when == "before" or self.watch == "strobe" and when == "after":
            want.append(line)
        if self.watch == "monitor" and when == "after":
            pass

    def program(self):
        bench, want = self.run()
        o = self.cell() + ["module top;", "  reg c0, c1, c2, rst; reg [0:0] en; reg [7:0] d; reg%s [15:0] s;" % (" signed" if self.ins[2].signed else "")]
        o += ["  genvar j;", f"  generate for (j = 0; j < {self.n}; j = j + 1) begin : u",
              "    cell_t c(.c0(c0), .c1(c1), .c2(c2), .rst(rst), .en(en), .d(d), .s(s), .seed(16'h1357 + j * 291));", "  end endgenerate"]
        for c, half in self.clocks:
            o.append(f"  initial begin #10 {c} = 0; forever #{half} {c} = ~{c}; end")
        for c in ("c0", "c1", "c2")[len(self.clocks):]:
            o.append(f"  initial {c} = 1'bz;")
        if self.watch in ("strobe", "display"):
            vs = [v for v in self.regs if not v.words]
            o.append(f"  always @(c0) if ($time > 60) ${self.watch}(\"w %0d" + " %b" * len(vs) + "\", $time, " + ", ".join(f"u[{self.n - 1}].c.{v.name}" for v in vs) + ");")
        return "\n".join(o + [bench, "endmodule", ""]), "\n".join(want) + "\n"


class Races:
    """Small designs where the order of the processes of one time step matters (11.4.2), and the set of
    results the standard allows: every interleaving, statement by statement, with each wire updated at any
    moment after what it reads. The state a program prints every few cycles must follow from the one before."""

    LIMIT = 1200

    def __init__(self, seed):
        g = self.g = Gen(seed)
        r = self.r = g.r
        w = r.choice([1, 2, 3, 4])
        g.width = lambda: r.choice([1, w])
        self.n = r.choice([1, 2, 4, 9])
        zero = lambda name, k=None: Var(name, (k or w) - 1, 0, False)
        self.shared = [zero("d"), zero("en", 1)]
        self.regs = [zero(f"r{i}") for i in range(r.randrange(2, 5))]
        self.seed = zero("seed", 4)
        env = self.regs + self.shared + [self.seed]
        self.wires, seen = [], list(env)
        for i in range(r.randrange(0, 4)):
            v = Var(f"w{i}", w - 1, 0, False, None, "wire")
            e = self.pure(seen, r.choice([1, 2]))
            self.wires.append((v, e, r.random() < 0.3 and bool(names(e) & {x.name for x in self.regs + self.shared})))   # @* needs an event
            seen.append(v)
        # clocked blocks of a cell, each with registers of its own; a register written with `=` too
        k = r.randrange(1, min(3, len(self.regs)) + 1)
        self.blocks = []
        for b in range(k):
            mine = self.regs[b::k]
            body = []
            for v in mine:
                op = "=" if r.random() < 0.25 else "<="
                s = (op, ("var", v.name), self.pure(seen, r.choice([1, 2])))
                body.append(("if", self.pure(seen, 1), [s], [(op, s[1], self.pure(seen, 1))] if r.random() < 0.5 else []) if r.random() < 0.4 else s)
            self.blocks.append((r.choice(["posedge"] * 4 + ["negedge"]), body))
        # who changes the inputs: a block of the same edge, or the bench around its edge
        own = lambda: self.pure(self.shared, 2)
        upd = lambda ops: [(r.choice(ops), ("var", v.name), own()) for v in r.sample(self.shared, r.randrange(1, 3)) for _ in range(r.choice([1, 1, 2]))]
        self.drive = [("posedge", upd(["=", "=", "<="]))] if r.random() < 0.6 else []
        some = lambda p: upd(["="]) if not self.drive and r.random() < p else []
        self.rise, self.high, self.fall, self.low = some(0.5), some(0.6), some(0.3), some(0.4)
        if not (self.drive or self.rise or self.high or self.fall or self.low):
            self.high = upd(["="])
        self.gaps = r.choice([("#5", "#5"), ("#1", "#1")])

    def pure(self, env, d):
        """An expression over whole variables, without x: small state spaces stay small."""
        r = self.r
        if d == 0 or r.random() < 0.15:
            if r.random() < 0.2:
                k = r.randrange(1, 5)
                n = r.getrandbits(k)
                return ("lit", k, False, vec(n, k), f"{k}'d{n}")
            return ("var", r.choice(env).name)
        q = r.random()
        if q < 0.75:
            return ("bin", r.choice(["+", "-", "^", "&", "|", "==", "<", "^", "+", ">>"]), self.pure(env, d - 1), self.pure(env, d - 1))
        if q < 0.85:
            return ("un", r.choice("~!^|&"), self.pure(env, d - 1))
        return ("cond", self.pure(env, d - 1), self.pure(env, d - 1), self.pure(env, d - 1))

    def source(self):
        r = self.r
        w = self.shared[0].msb
        o = [f"module cell_t(input clk, input [{w}:0] d, input [0:0] en, input [3:0] seed);"]
        o += [f"  {v.decl()};" for v in self.regs]
        for v, e, proc in self.wires:
            o += [f"  {v.decl('reg')}; always @* {v.name} = {text(e)};"] if proc else [f"  {v.decl('wire')}; assign {v.name} = {text(e)};"]
        for e, body in self.blocks:
            o += [f"  always @({e} clk) begin"] + stmts(body, "    ") + ["  end"]
        o += ["endmodule", "module top;", f"  reg clk; reg [{w}:0] d; reg [0:0] en; integer i;", "  genvar j;",
              f"  generate for (j = 0; j < {self.n}; j = j + 1) begin : u", "    cell_t c(clk, d, en, 4'd3 + j * 5);", "  end endgenerate"]
        for e, body in self.drive:
            o += [f"  always @({e} clk) begin"] + stmts(body, "    ") + ["  end"]
        shown = ", ".join(f"u[{i}].c.{v.name}" for i in range(self.n) for v in self.regs)
        show = "    $display(\"%b %b" + " %b" * (self.n * len(self.regs)) + "\", d, en, " + shown + ");"
        o += ["  initial begin", "    clk = 0; d = 1; en = 0; #1;"]
        o += [f"    u[{i}].c.{v.name} = {r.getrandbits(v.w)};" for i in range(self.n) for v in self.regs]
        o += ["    #1;", show]
        self.runs = [r.choice([1, 2, 3, 4]) for _ in range(10)]
        for n in self.runs:
            o.append(f"    repeat ({n}) begin")
            o += stmts(self.rise, "      ") + ["      clk = 1;"] + stmts(self.high, "      ") + [f"      {self.gaps[0]};"]
            o += stmts(self.fall, "      ") + ["      clk = 0;"] + stmts(self.low, "      ") + [f"      {self.gaps[1]};", "    end", show]
        o += ["    $finish;", "  end", "endmodule", ""]
        return "\n".join(o)

    # A state: the values, the pending updates, the statements each process still has to run, the wires to update.
    def step_set(self, start, edge_, before, after):
        """Every state the design can settle in after `before; clk = edge_; after`."""
        blocks = [b for e, b in self.blocks + self.drive if e == edge_]
        reads = {v.name: names(e) for v, e, _ in self.wires}
        exprs = {v.name: (e, v.w) for v, e, _ in self.wires}
        bench = tuple(map(freeze, before)) + (("clk",),) + tuple(map(freeze, after))
        first = (tuple(sorted(start.items())), (), (bench,), frozenset())
        seen, todo, done = {first}, [first], set()
        env = self.env
        while todo:
            vals, nba, procs, dirty = todo.pop()
            if len(seen) > self.LIMIT:
                return None
            if not any(procs) and not dirty:
                if not nba:
                    done.add(vals)
                    continue
                procs, vals, nba, moved = (), dict(vals), (), nba   # the updates, in the order they were made
                for name, bits in moved:
                    if vals[name] != bits:
                        vals[name] = bits
                        dirty = dirty | {x for x in reads if name in reads[x]}
                nxt = [(tuple(sorted(vals.items())), (), (), dirty)]
            else:
                nxt = []
                table = dict(vals)
                for k, v in table.items():
                    env.val[k] = list(v)
                for x in dirty:
                    e, w = exprs[x]
                    bits = "".join(env.assigned(e, w))
                    t, more = dict(table), dirty - {x}
                    if t[x] != bits:
                        t[x] = bits
                        more = more | {y for y in reads if x in reads[y]}
                    nxt.append((tuple(sorted(t.items())), nba, procs, more))
                for i, p in enumerate(procs):
                    if not p:
                        continue
                    s, rest = p[0], p[1:]
                    put = lambda q: tuple(sorted(q2 for q2 in procs[:i] + (q,) + procs[i + 1:] if q2))
                    if s[0] == "clk":
                        nxt.append((vals, nba, put(rest) + tuple(tuple(map(freeze, b)) for b in blocks), dirty))
                    elif s[0] == "if":
                        nxt.append((vals, nba, put((s[2] if truth(env.self_(s[1])) == "1" else s[3]) + rest), dirty))
                    else:
                        name = s[1][1]
                        bits = "".join(env.assigned(s[2], env.vars[name].w))
                        if s[0] == "<=":
                            nxt.append((vals, nba + ((name, bits),), put(rest), dirty))
                        elif table[name] == bits:
                            nxt.append((vals, nba, put(rest), dirty))
                        else:
                            t = dict(table)
                            t[name] = bits
                            nxt.append((tuple(sorted(t.items())), nba, put(rest), dirty | {x for x in reads if name in reads[x]}))
            for n in nxt:
                if n not in seen:
                    seen.add(n)
                    todo.append(n)
        return done

    def check(self, out):
        """'' when every printed state can follow from the one before, else what cannot."""
        self.env = Env(self.regs + self.shared + [self.seed] + [v for v, _, _ in self.wires])
        lines = [l.split() for l in out.splitlines()]
        if len(lines) != len(self.runs) + 1:
            return f"{len(lines)} lines"
        k, checked = len(self.regs), 0
        memo = self.memo = getattr(self, "memo", {})
        for i in range(self.n):
            def state(l):
                s = {"d": l[0][::-1], "en": l[1][::-1], "seed": "".join(vec(3 + i * 5, 4))}
                s.update({v.name: l[2 + i * k + j][::-1] for j, v in enumerate(self.regs)})
                for n, b in s.items():
                    self.env.val[n] = list(b)
                for v, e, _ in self.wires:
                    self.env.val[v.name] = self.env.assigned(e, v.w)
                    s[v.name] = "".join(self.env.val[v.name])
                return s
            for at, n in enumerate(self.runs):
                now = {tuple(sorted(state(lines[at]).items()))}
                for _ in range(n):
                    for args in (("posedge", self.rise, self.high), ("negedge", self.fall, self.low)):
                        nxt = set()
                        for s in now:
                            key = (s, args[0])
                            if key not in memo:
                                memo[key] = self.step_set(dict(s), *args)
                            more = memo[key]
                            if more is None or len(nxt) > 40:
                                nxt = None
                                break
                            nxt |= more
                        now = nxt
                        if now is None:
                            break
                    if now is None:
                        break
                if now is None:
                    continue
                checked += 1
                if tuple(sorted(state(lines[at + 1]).items())) not in now:
                    return f"instance {i}, line {at + 2}: `{' '.join(lines[at + 1])}` cannot follow `{' '.join(lines[at])}` in {n} cycles"
        self.checked = checked
        return ""


def freeze(s):
    """Statements and expressions as tuples only: hashable and ordered."""
    return tuple(map(freeze, s)) if isinstance(s, (tuple, list)) else s


def names(e):
    if e[0] == "var":
        return {e[1]}
    return set().union(*[names(x) for x in e[1:] if isinstance(x, tuple)], set())


def mentions(e, name):
    return any(x == name or isinstance(x, (tuple, list)) and mentions(x, name) for x in e)


if __name__ == "__main__":
    import sys
    src, want = program(int(sys.argv[1]) if len(sys.argv) > 1 else 1)
    print(src)
    print("/*\n" + want + "*/")
