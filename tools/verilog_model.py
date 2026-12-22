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
        at = 0
        for name, word, rng in self.places(l):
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


def stmts(body, pad, asg="="):
    out = []
    for s in body:
        k = s[0]
        if k == "=":
            out.append(f"{pad}{text(s[1])} {asg} {text(s[2])};")
        elif k == "if":
            out.append(f"{pad}if ({text(s[1])}) begin")
            out += stmts(s[2], pad + "  ")
            out.append(f"{pad}end else begin")
            out += stmts(s[3], pad + "  ")
            out.append(f"{pad}end")
        elif k == "case":
            out.append(f"{pad}{s[1]} ({text(s[2])})")
            for xs, b in s[3]:
                out.append(f"{pad}  {', '.join(map(text, xs))}: begin")
                out += stmts(b, pad + "    ")
                out.append(f"{pad}  end")
            out.append(f"{pad}  default: begin")
            out += stmts(s[4], pad + "    ")
            out.append(f"{pad}  end")
            out.append(f"{pad}endcase")
        elif k == "for":
            out.append(f"{pad}for ({s[1]} = 0; {s[1]} < {s[2]}; {s[1]} = {s[1]} + 1) begin")
            out += stmts(s[3], pad + "  ")
            out.append(f"{pad}end")
        elif k == "repeat":
            out.append(f"{pad}repeat ({text(s[1])}) begin")
            out += stmts(s[2], pad + "  ")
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


def mentions(e, name):
    return any(x == name or isinstance(x, (tuple, list)) and mentions(x, name) for x in e)


if __name__ == "__main__":
    import sys
    src, want = program(int(sys.argv[1]) if len(sys.argv) > 1 else 1)
    print(src)
    print("/*\n" + want + "*/")
