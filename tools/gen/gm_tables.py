#!/usr/bin/env python3
"""Writes src/gm/gm_tables.h: the tables and polynomial coefficients of the math library.

Everything follows from its definition with 60-digit arithmetic (Python's decimal, nothing
else); polynomials are weighted minimax fits (Remez exchange). Deterministic. The output is
checked in, so no build needs Python. Usage: gm_tables.py > src/gm/gm_tables.h
(errors and ranges go to stderr)."""
import struct, sys
from decimal import Decimal as D, getcontext, ROUND_HALF_EVEN, ROUND_FLOOR
from functools import lru_cache

getcontext().prec = 60
ONE = D(1)

def bits(x): return struct.unpack("<Q", struct.pack("<d", x))[0]
def fromb(b): return struct.unpack("<d", struct.pack("<Q", b))[0]
def hexf(x):
    return float(x).hex()

# ---- functions in 60 digits ----
def series(first, ratio, x0=None):
    s, t, n = first, first, 0
    while t != 0 and abs(t) > abs(s) * D(10) ** -62 + D(10) ** -120:
        n += 1
        t = t * ratio(n)
        s += t
    return s
def dsin(x): return series(x, lambda n: -x * x / ((2 * n) * (2 * n + 1))) if x else D(0)
def dcos(x): return series(ONE, lambda n: -x * x / ((2 * n - 1) * (2 * n)))
def dsinh(x): return series(x, lambda n: x * x / ((2 * n) * (2 * n + 1))) if x else D(0)
def dcosh(x): return series(ONE, lambda n: x * x / ((2 * n - 1) * (2 * n)))
def datan_small(x):
    s, p, n = D(0), x, 0
    while p != 0 and abs(p) > D(10) ** -75:
        s += p / (2 * n + 1) if n % 2 == 0 else -p / (2 * n + 1)
        p *= x * x
        n += 1
    return s
def datan(x):   # x -> x / (1 + sqrt(1 + x^2)) twice
    k = 1
    while abs(x) > D("0.1"):
        x = x / (1 + (1 + x * x).sqrt())
        k *= 2
    return k * datan_small(x)
def dasin(x): return datan(x / (1 - x * x).sqrt()) if abs(x) < 1 else PI / 2
getcontext().prec = 420   # 2 / pi to 1,200 bits for the reduction of large arguments
def pi_machin():
    def at(q):
        s, p, n = D(0), ONE / q, 0
        while p > D(10) ** -425:
            s += p / (2 * n + 1) if n % 2 == 0 else -p / (2 * n + 1)
            p /= q * q
            n += 1
        return s
    return 4 * (4 * at(5) - at(239))
PI_LONG = pi_machin()
TWO_OVER_PI = 2 / PI_LONG
getcontext().prec = 60
PI = +PI_LONG
LN2, LN10 = D(2).ln(), D(10).ln()

# ---- minimax ----
def solve(a, y):
    n = len(y)
    a = [r[:] + [v] for r, v in zip(a, y)]
    for i in range(n):
        p = max(range(i, n), key=lambda r: abs(a[r][i]))
        a[i], a[p] = a[p], a[i]
        for r in range(i + 1, n):
            f = a[r][i] / a[i][i]
            if f:
                for c in range(i, n + 1): a[r][c] -= f * a[i][c]
    x = [D(0)] * n
    for i in reversed(range(n)):
        x[i] = (a[i][n] - sum(a[i][c] * x[c] for c in range(i + 1, n))) / a[i][i]
    return x
def horner(c, z):
    s = D(0)
    for v in reversed(c): s = s * z + v
    return s
def minimax(g, w, lo, hi, n, what):
    """n coefficients p(z) = sum c_k z^k with |w(z) (p(z) - g(z))| levelled on [lo, hi]."""
    lo, hi = D(lo), D(hi)
    g = lru_cache(maxsize=None)(g)
    m = 40 * (n + 1)
    grid = [lo + (hi - lo) * (1 - dcos(PI * i / m)) / 2 for i in range(m + 1)]
    grid = [z for z in grid if w(z) != 0]
    gv, wv = [g(z) for z in grid], [w(z) for z in grid]
    idx = [round(i * (len(grid) - 1) / n) for i in range(n + 1)]
    for _ in range(12):
        a, y = [], []
        for j, i in enumerate(idx):
            row = [D(1)]
            for _k in range(n - 1): row.append(row[-1] * grid[i])
            a.append(row + [(ONE if j % 2 == 0 else -ONE) / wv[i]])
            y.append(gv[i])
        sol = solve(a, y)
        c = sol[:n]
        err = [wv[i] * (horner(c, grid[i]) - gv[i]) for i in range(len(grid))]
        # one extremum per run of equal sign
        ext, start = [], 0
        for i in range(1, len(err) + 1):
            if i == len(err) or (err[i] > 0) != (err[start] > 0):
                ext.append(max(range(start, i), key=lambda q: abs(err[q])))
                start = i
        while len(ext) > n + 1:
            ext.pop(0 if abs(err[ext[0]]) < abs(err[ext[-1]]) else -1)
        if len(ext) < n + 1: break
        done = ext == idx
        idx = ext
        if done: break
    rc = [float(v) for v in c]
    worst = max(abs(wv[i] * (horner([D(v) for v in rc], grid[i]) - gv[i])) for i in range(len(grid)))
    sys.stderr.write(f"{what}: {n} coefficients on [{float(lo):.4g}, {float(hi):.4g}], error 2^{float(worst.ln() / LN2):.1f}\n")
    return rc

out = []
def scalar(name, v): out.append(f"inline constexpr double {name} = {hexf(v)};")
def array(name, vals, note=""):
    out.append(f"inline constexpr double {name}[{len(vals)}] = {{{note}")
    for i in range(0, len(vals), 4): out.append("    " + ", ".join(hexf(v) for v in vals[i:i + 4]) + ",")
    out.append("};")
def cut(x, b):
    """x to b significant bits, to nearest"""
    if x == 0: return D(0)
    e = 0
    ax = abs(x)
    while ax >= 1: ax /= 2; e += 1
    while ax < D("0.5"): ax *= 2; e -= 1
    s = D(2) ** (b - e)
    return (x * s).to_integral_value(ROUND_HALF_EVEN) / s
def grid_round(x, b):
    s = D(2) ** b
    return (x * s).to_integral_value(ROUND_HALF_EVEN) / s

out += ["// Written by tools/gen/gm_tables.py; do not edit.", "#pragma once", "#include <cstdint>", "namespace vams::gm::tab {"]

# ---- exp: 2^(j/16) = T[j] (1 + Tail[j]); x = k ln2 / 16 + r ----
out.append("// exp: 2^(j / 16) = kExpT[j] (1 + kExpTail[j]); |r| <= ln 2 / 32")
T = [(LN2 * j / 16).exp() for j in range(16)]
array("kExpT", [float(t) for t in T])
array("kExpTail", [float((t - D(float(t))) / D(float(t))) for t in T])
scalar("kInvLn2x16", float(16 / LN2))
h = cut(LN2 / 16, 38)
l = cut(LN2 / 16 - h, 38)
scalar("kLn2o16Hi", float(h))
scalar("kLn2o16Lo", float(l))
R = LN2 / 32 * D("1.0001")
array("kExpP", minimax(lambda r: (r.exp() - 1 - r) / (r * r) if abs(r) > D("1e-12") else D("0.5") + r / 6, lambda r: r * r, -R, R, 6, "exp"))
array("kSinhR", minimax(lambda z: (dsinh(z.sqrt()) / z.sqrt() - 1) / z if z > D("1e-20") else ONE / 6 + z / 120, lambda z: z * z.sqrt(), 0, R * R, 3, "sinh r"))
array("kCoshR", minimax(lambda z: (dcosh(z.sqrt()) - 1) / z if z > D("1e-20") else ONE / 2 + z / 24, lambda z: z, 0, R * R, 3, "cosh r"))

# ---- log: z in [OFF, 2 OFF), 16 intervals, c short ----
OFF = 0x3fe6000000000000   # 0.6875
best = None
def intervals(off):
    r = []
    for i in range(16):
        a, b = off + (i << 48), off + ((i + 1) << 48) - 1
        def z(v): return D(fromb(v - ((v - off) & (0xfff << 52))))
        r.append((z(a), z(b)))
    return r
def table(off):
    rows, worst = [], D(0)
    for a, b in intervals(off):
        cand = None
        if a <= 1 <= b: cand = (max(1 - a, b - 1), ONE)
        else:
            for j in range(64, 200):
                c = D(j) / 128
                m = max(abs(a * c - 1), abs(b * c - 1))
                if cand is None or m < cand[0]: cand = (m, c)
        rows.append(cand[1])
        worst = max(worst, cand[0])
    return worst, rows
for frac in range(0, 1 << 12):   # where the intervals begin: the smallest |r| over all of them
    off = 0x3fe5000000000000 + (frac << 36)
    if frac % 16: continue
    w, rows = table(off)
    if best is None or w < best[0]: best = (w, off, rows)
RL, OFF, C = best
sys.stderr.write(f"log: OFF {OFF:#x} ({fromb(OFF)}), |r| <= {float(RL):.5f}, c {[float(c) for c in C]}\n")
out.append(f"// log: x = 2^k z, z in [{fromb(OFF)}, {2 * fromb(OFF)}), c = kLogC[i] (8 significant bits): r = z c - 1, |r| <= {float(RL):.5f}")
out.append(f"inline constexpr uint64_t kLogOff = {OFF:#x};")
hi = [grid_round(-c.ln(), 42) if c != 1 else D(0) for c in C]
array("kLogC", [float(c) for c in C])
array("kLogHi", [float(x) for x in hi], "   // -ln c to 2^-42")
array("kLogLo", [float(-c.ln() - x) if c != 1 else 0.0 for c, x in zip(C, hi)])
h = grid_round(LN2, 42)
l = cut(LN2 - h, 42)
scalar("kLn2Hi", float(h))
scalar("kLn2Lo", float(l))
RL *= D("1.0001")
def lg(r): return ((1 + r).ln() - r + r * r / 2) / (r ** 3) if abs(r) > D("1e-9") else ONE / 3 - r / 4 + r * r / 5
array("kLogP", minimax(lg, lambda r: r * r, -RL, RL, 7, "log"), "   // ln(1 + r) = r - r^2 / 2 + r^3 P(r)")
array("kLogQ", minimax(lg, lambda r: r * r, -RL, RL, 10, "log, for pow"), "   // the same, for pow")
i10 = 1 / LN10
scalar("kInvLn10Hi", float(i10))
scalar("kInvLn10Lo", float(i10 - D(float(i10))))

# ---- sin, cos, tan ----
out.append("// sin, cos, tan: x = n pi / 2 + r")
P = PI / 2
parts = []
rest = P
for k in range(2):
    p = D(float(rest))
    parts.append(p); rest -= p
for k, p in enumerate(parts): scalar(f"kPio2_{k + 1}", float(p))
scalar("kPio2_3", float(rest))
scalar("k2oPi", float(1 / P))
scalar("kPio2Hi", float(P)); scalar("kPio2Lo", float(P - D(float(P))))
Z = (PI / 4) ** 2 * D("1.00001")
array("kSinP", minimax(lambda z: (dsin(z.sqrt()) / z.sqrt() - 1) / z if z > D("1e-20") else -ONE / 6 + z / 120, lambda z: z, 0, Z, 6, "sin"))
array("kCosP", minimax(lambda z: (dcos(z.sqrt()) - 1 + z / 2) / (z * z) if z > D("1e-12") else ONE / 24 - z / 720, lambda z: z * z, 0, Z, 6, "cos"))
Z = (PI / 8) ** 2 * D("1.00001")
array("kTanP", minimax(lambda z: (dsin(z.sqrt()) / dcos(z.sqrt()) / z.sqrt() - 1) / z if z > D("1e-20") else ONE / 3 + z * 2 / 15, lambda z: z, 0, Z, 9, "tan"))
getcontext().prec = 420
big = int((TWO_OVER_PI * (D(2) ** 1280)).to_integral_value(ROUND_FLOOR))   # bits after the point
getcontext().prec = 60
words = [0, 0] + [(big >> (1280 - 32 * (k + 1))) & 0xffffffff for k in range(40)]
out.append("// 2 / pi: 64 zero bits, then its fraction, as overlapping pairs of 32-bit words")
pairs = [(words[k] << 32) | words[k + 1] for k in range(39)]
out.append(f"inline constexpr uint64_t k2oPiBits[{len(pairs)}] = {{")
for k in range(0, len(pairs), 4): out.append("    " + ", ".join(f"0x{v:016x}" for v in pairs[k:k + 4]) + ",")
out.append("};")

# ---- asin ----
out.append("// asin x = x + x^3 P(x^2), |x| <= 1/2")
array("kAsinP", minimax(lambda z: (dasin(z.sqrt()) / z.sqrt() - 1) / z if z > D("1e-20") else ONE / 6 + z * 3 / 40, lambda z: z, 0, D("0.25"), 14, "asin"))

# ---- atan: 16 intervals of half an octave from 1/16 to 16; entry 0 is c = 0, entry 15 is 1/x ----
out.append("// atan x = atan c + atan((x - c) / (1 + x c)); i = the lowest exponent bits and the first bit of the mantissa of x in [1/16, 16)")
base = (bits(0.0625) >> 51) & 15
cs, tmax = [None] * 16, D(0)
SLACK = D("1.02")   # atan2 finds the interval from a ratio known to 2 %
for q in range(16):
    lo = D(2) ** (q // 2 - 4) * (D("1.5") if q % 2 else 1)
    hi2 = D(2) ** (q // 2 - 4) * (2 if q % 2 else D("1.5"))
    if q == 0: c = D(0); t = hi2 * SLACK
    elif q == 15: c = None; t = 1 / (lo / SLACK)
    else:
        bestc = None
        a, b = lo / SLACK, hi2 * SLACK
        for j in range(32, 64):
            c0 = D(j) / 64 * D(2) ** (q // 2 - 3)
            t0 = max(abs((a - c0) / (1 + a * c0)), abs((b - c0) / (1 + b * c0)))
            if bestc is None or t0 < bestc[0]: bestc = (t0, c0)
        t, c = bestc
    tmax = max(tmax, t)
    cs[(base + q) & 15] = c
at = [PI / 2 if c is None else datan(c) for c in cs]
array("kAtanC", [0.0 if c is None else float(c) for c in cs])
array("kAtanHi", [float(a) for a in at])
array("kAtanLo", [float(a - D(float(a))) for a in at])
scalar("kPiHi", float(PI)); scalar("kPiLo", float(PI - D(float(PI))))
Z = (tmax * D("1.0001")) ** 2
sys.stderr.write(f"atan: |t| <= {float(tmax):.4f}\n")
array("kAtanP", minimax(lambda z: (datan(z.sqrt()) / z.sqrt() - 1) / z if z > D("1e-20") else -ONE / 3 + z / 5, lambda z: z, 0, Z, 6, "atan"))

# ---- small arguments of sinh, tanh, expm1 ----
out.append("// sinh x = x + x^3 P(x^2), |x| <= 0.35; expm1 x = x + x^2 / 2 + x^3 P(x), |x| <= 0.17")
array("kSinhP", minimax(lambda z: (dsinh(z.sqrt()) / z.sqrt() - 1) / z if z > D("1e-20") else ONE / 6 + z / 120, lambda z: z, 0, D("0.36") ** 2, 5, "sinh"))
X = D("0.1701")
array("kExpm1P", minimax(lambda r: (r.exp() - 1 - r - r * r / 2) / (r ** 3) if abs(r) > D("1e-9") else ONE / 6 + r / 24, lambda r: r * r, -X, X, 8, "expm1"))
out.append("}  // namespace vams::gm::tab")
print("\n".join(out))

# ---- the worst case of the trigonometric reduction: how close a double comes to n pi / 2 ----
if "--reduction" in sys.argv:
    from math import frexp
    worst = {}
    rest = P - sum(parts)
    for n in range(1, 1 << 17):
        x = float(n * P)
        for v in (x,):
            r = abs(D(v) - n * P)
            b = n.bit_length()
            if b not in worst or r < worst[b][0]: worst[b] = (r, n)
    for b in sorted(worst): sys.stderr.write(f"  n < 2^{b}: closest {float(worst[b][0]):.3g} at n = {worst[b][1]}\n")
