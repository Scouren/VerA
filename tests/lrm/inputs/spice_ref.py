#!/usr/bin/env python3
"""Writes tests/lrm/E_spice_devices.vams: the semiconductors of stdlib/spice_primitives.vams against a
second statement of the textbook equations (this file, by region, in Python), solved here with
its own Newton iteration and finite differences. Nothing here comes from a run of vamsc.

    python3 tests/lrm/inputs/spice_ref.py > tests/lrm/E_spice_devices.vams
"""
import math, cmath
K, Q = 1.380649e-23, 1.602176634e-19
GMIN = 1e-12
def eg(t): return 1.16 - 7.02e-4 * t * t / (t + 1108)
def pot(v0, t, tn): return v0 * t / tn - 3 * K * t / Q * math.log(t / tn) - eg(tn) * t / tn + eg(t)
def cap(c, m, v0, t, tn): return c * (1 + m * (4e-4 * (t - tn) + 1 - pot(v0, t, tn) / v0))
def simpson(f, a, b, n=400):
    h = (b - a) / n
    return h / 3 * sum((1 if i in (0, n) else 4 if i % 2 else 2) * f(a + i * h) for i in range(n + 1))
def dep(v, vj, m, fc):   # the charge as the integral of the capacitance, in closed form by region
    lim = fc * vj
    if m == 0: return v
    below = lambda u: -vj / (1 - m) * ((1 - u / vj) ** (1 - m) - 1)
    if v <= lim: return below(v)
    c0 = (1 - fc) ** -m
    slope = m / vj * (1 - fc) ** (-m - 1)
    return below(lim) + c0 * (v - lim) + slope * (v - lim) ** 2 / 2

class Dev:
    """terminals + internal nodes; f(v, T) -> (currents into the device at each node, charges)"""
    def __init__(s, term, inner, f): s.term, s.inner, s.f = term, inner, f
    def solve(s, vt, T):
        names = s.term + s.inner
        v = dict(vt)
        for n in s.inner: v[n] = vt[n[0]]
        for it in range(500):
            i0, _ = s.f(v, T)
            r = [i0[n] for n in s.inner]
            if not s.inner: break
            J = [[0.0] * len(s.inner) for _ in s.inner]
            for c, n in enumerate(s.inner):
                h = 1e-7
                w = dict(v); w[n] += h; ip, _ = s.f(w, T)
                w[n] -= 2 * h; im, _ = s.f(w, T)
                for a, m in enumerate(s.inner): J[a][c] = (ip[m] - im[m]) / (2 * h)
            d = lin(J, [-x for x in r])
            big = max(abs(x) for x in d)
            k = min(1.0, 0.05 / big) if big > 0 else 1
            for n, x in zip(s.inner, d): v[n] += k * x
            if big < 1e-15: break
        return v
    def y(s, vt, T, f):
        """Y matrix column by terminal: small-signal terminal currents for 1 V at terminal t"""
        v = s.solve(vt, T); names = s.term + s.inner; w = 2 * math.pi * f
        Y = [[0j] * len(names) for _ in names]
        for c, n in enumerate(names):
            def at(h):
                u = dict(v); u[n] += h; return s.f(u, T)
            h = 1e-3   # two central differences and Richardson: the error is of order h^6 after three
            def cd(h):
                (ip, qp), (im, qm) = at(h), at(-h)
                return [(ip[m] - im[m]) / (2 * h) + 1j * w * (qp[m] - qm[m]) / (2 * h) for m in names]
            a, b, d = cd(h), cd(h / 2), cd(h / 4)
            for r in range(len(names)):
                p, q2 = (4 * b[r] - a[r]) / 3, (4 * d[r] - b[r]) / 3
                Y[r][c] = (16 * q2 - p) / 15
        return names, Y
    def yred(s, vt, T, f, drive):
        names, Y = s.y(vt, T, f); nt = len(s.term)
        if s.inner:
            A = [[Y[r][c] for c in range(nt, len(names))] for r in range(nt, len(names))]
            x = lin(A, [-Y[r][names.index(drive)] for r in range(nt, len(names))])
        else: x = []
        return {t: Y[r][names.index(drive)] + sum(Y[r][nt + k] * x[k] for k in range(len(x))) for r, t in enumerate(s.term)}
def lin(A, b):
    n = len(b); A = [list(r) + [x] for r, x in zip(A, b)]
    for i in range(n):
        p = max(range(i, n), key=lambda r: abs(A[r][i])); A[i], A[p] = A[p], A[i]
        for r in range(n):
            if r != i:
                k = A[r][i] / A[i][i]
                for c in range(i, n + 1): A[r][c] -= k * A[i][c]
    return [A[i][n] / A[i][i] for i in range(n)]

def diode(p, T):
    P = dict(area=1, IS=1e-14, rs=0, n=1, tt=0, cjo=0, vj=1, m=.5, eg=1.11, xti=3, fc=.5, bv=0, ibv=1e-3, tnom=27); P.update(p); g = P.__getitem__
    tn = g('tnom') + 273.15
    def f(v, T):
        vt = K * T / Q; nv = g('n') * vt; ar = g('area')
        Is = ar * g('IS') * (T / tn) ** (g('xti') / g('n')) * math.exp((T / tn - 1) * g('eg') / nv)
        I = dict.fromkeys(v, 0.0); C = dict.fromkeys(v, 0.0)
        a = 'ai' if g('rs') else 'a'
        vd = v[a] - v['c']
        fwd = Is * math.expm1(vd / nv)
        i = fwd + GMIN * vd
        if g('bv'): i -= ar * g('ibv') * (math.exp(-(g('bv') + vd) / vt) - math.exp(-g('bv') / vt))
        q = g('tt') * fwd + ar * cap(g('cjo'), g('m'), g('vj'), T, tn) * dep(vd, pot(g('vj'), T, tn), g('m'), g('fc'))
        if g('rs'):
            ir = (v['a'] - v['ai']) * ar / g('rs'); I['a'] += ir; I['ai'] -= ir
        I[a] += i; I['c'] -= i; C[a] += q; C['c'] -= q
        return I, C
    return Dev(['a', 'c'], ['ai'] if P['rs'] else [], f)

def bjt(p, T):
    P = dict(area=1, type=1, IS=1e-16, bf=100, nf=1, vaf=0, ikf=0, ise=0, ne=1.5, br=1, nr=1, var=0, ikr=0, isc=0, nc=2, rb=0, irb=0, rbm=0, re=0, rc=0,
             cje=0, vje=.75, mje=.33, tf=0, xtf=0, vtf=0, itf=0, cjc=0, vjc=.75, mjc=.33, xcjc=1, tr=0, cjs=0, vjs=.75, mjs=0, xtb=0, eg=1.11, xti=3, fc=.5, tnom=27)
    P.update(p); g = P.__getitem__; tn = g('tnom') + 273.15; s = g('type')
    inner = [n + 'i' for n in 'cbe' if P['r' + n]]
    def f(v, T):
        vt = K * T / Q; ar = g('area'); r = T / tn
        lnr = g('xti') * math.log(r) + (r - 1) * g('eg') / vt
        Is, bfx, brx = ar * g('IS') * math.exp(lnr), g('bf') * r ** g('xtb'), g('br') * r ** g('xtb')
        Ise, Isc = ar * g('ise') * math.exp(lnr / g('ne')) / r ** g('xtb'), ar * g('isc') * math.exp(lnr / g('nc')) / r ** g('xtb')
        I = dict.fromkeys(v, 0.0); C = dict.fromkeys(v, 0.0)
        N = {n: (n + 'i' if n + 'i' in v else n) for n in 'cbe'}
        def two(D, a, b, x): D[a] += x; D[b] -= x
        vbe, vbc = s * (v[N['b']] - v[N['e']]), s * (v[N['b']] - v[N['c']])
        iF, iR = Is * math.expm1(vbe / g('nf') / vt), Is * math.expm1(vbc / g('nr') / vt)
        q1 = 1 / (1 - (vbc / g('vaf') if g('vaf') else 0) - (vbe / g('var') if g('var') else 0))
        q2 = (iF / ar / g('ikf') if g('ikf') else 0) + (iR / ar / g('ikr') if g('ikr') else 0)
        qb = q1 / 2 + math.sqrt(q1 * q1 / 4 + q1 * q1 * q2)
        ibe = iF / bfx + Ise * math.expm1(vbe / g('ne') / vt); ibc = iR / brx + Isc * math.expm1(vbc / g('nc') / vt)
        two(I, N['c'], N['e'], s * (iF - iR) / qb)
        two(I, N['b'], N['e'], s * (ibe + GMIN * vbe)); two(I, N['b'], N['c'], s * (ibc + GMIN * vbc))
        ff = 1.0
        if g('xtf') and vbe > 0: ff += g('xtf') * (iF / (iF + ar * g('itf')) if g('itf') else 1) ** 2 * (math.exp(vbc / 1.44 / g('vtf')) if g('vtf') else 1)
        two(C, N['b'], N['e'], s * (g('tf') * ff * iF / qb + ar * cap(g('cje'), g('mje'), g('vje'), T, tn) * dep(vbe, pot(g('vje'), T, tn), g('mje'), g('fc'))))
        cjc = ar * cap(g('cjc'), g('mjc'), g('vjc'), T, tn); pc = pot(g('vjc'), T, tn)
        two(C, N['b'], N['c'], s * (g('tr') * iR + g('xcjc') * cjc * dep(vbc, pc, g('mjc'), g('fc'))))
        two(C, 'b', N['c'], s * (1 - g('xcjc')) * cjc * dep(s * (v['b'] - v[N['c']]), pc, g('mjc'), g('fc')))
        two(C, 's', N['c'], s * ar * cap(g('cjs'), g('mjs'), g('vjs'), T, tn) * dep(s * (v['s'] - v[N['c']]), pot(g('vjs'), T, tn), g('mjs'), 0))
        ib = ibe + ibc
        if g('rb'):
            rm = g('rbm') or g('rb')
            if g('irb'):
                x = ib / ar / g('irb')
                z = (-1 + math.sqrt(1 + 144 * x / math.pi ** 2)) / (24 / math.pi ** 2 * math.sqrt(x)); t = math.tan(z)
                rbb = rm + 3 * (g('rb') - rm) * (t - z) / z / t / t
            else: rbb = rm + (g('rb') - rm) / qb
            two(I, 'b', 'bi', (v['b'] - v['bi']) * ar / rbb)
        if g('rc'): two(I, 'c', 'ci', (v['c'] - v['ci']) * ar / g('rc'))
        if g('re'): two(I, 'e', 'ei', (v['e'] - v['ei']) * ar / g('re'))
        return I, C
    return Dev(['c', 'b', 'e', 's'], inner, f)

def mosfet(p, T):
    P = dict(w=1e-4, l=1e-4, ad=0, AS=0, pd=0, ps=0, nrd=1, nrs=1, type=1, vto=0, kp=2e-5, gamma=0, phi=.6, rd=0, rs=0, cbd=0, cbs=0, IS=1e-14, pb=.8, cgso=0, cgdo=0,
             cgbo=0, rsh=0, cj=0, mj=.5, cjsw=0, mjsw=.5, js=0, tox=0, ld=0, fc=.5, tnom=27); P['lambda'] = 0
    P.update(p); g = P.__getitem__; tn = g('tnom') + 273.15; s = g('type')
    rd, rs = g('rd') or g('rsh') * g('nrd'), g('rs') or g('rsh') * g('nrs')
    def f(v, T):
        vt = K * T / Q; L = g('l') - 2 * g('ld'); I = dict.fromkeys(v, 0.0); C = dict.fromkeys(v, 0.0)
        def two(D, a, b, x): D[a] += x; D[b] -= x
        D, S = ('di' if rd else 'd'), ('si' if rs else 's')
        ph = pot(g('phi'), T, tn)
        # flat band moves with half the gap and half the surface potential (n+ gate on p, or the mirror)
        vfb = s * g('vto') - g('phi') - g('gamma') * math.sqrt(g('phi')) + (eg(tn) - eg(T)) / 2 - (ph - g('phi')) / 2
        n = {k: s * v[k] for k in v}
        hi, lo = (D, S) if n[D] >= n[S] else (S, D)
        vgs, vds, vbs = n['g'] - n[lo], n[hi] - n[lo], n['b'] - n[lo]
        root = math.sqrt(ph - vbs) if vbs <= 0 else max(0, math.sqrt(ph) - vbs / 2 / math.sqrt(ph))
        vth = vfb + ph + g('gamma') * root
        beta = g('kp') * (T / tn) ** -1.5 * g('w') / L; ov = vgs - vth
        i = 0.0
        if ov > 0: i = (beta * vds * (ov - vds / 2) if vds < ov else beta / 2 * ov ** 2) * (1 + g('lambda') * vds)
        two(I, hi, lo, s * i)
        eta = math.exp(eg(tn) * Q / K / tn - eg(T) / vt)
        both = g('js') and g('ad') and g('AS')
        for nd, ar, pe, c0 in ((D, g('ad'), g('pd'), g('cbd')), (S, g('AS'), g('ps'), g('cbs'))):
            vj = n['b'] - n[nd]; pb = pot(g('pb'), T, tn)
            two(I, 'b', nd, s * ((g('js') * ar if both else g('IS')) * eta * math.expm1(vj / vt) + GMIN * vj))
            two(C, 'b', nd, s * (cap(c0 or g('cj') * ar, g('mj'), g('pb'), T, tn) * dep(vj, pb, g('mj'), g('fc')) + cap(g('cjsw') * pe, g('mjsw'), g('pb'), T, tn) * dep(vj, pb, g('mjsw'), g('fc'))))
        two(C, 'g', S, g('cgso') * g('w') * (v['g'] - v[S])); two(C, 'g', D, g('cgdo') * g('w') * (v['g'] - v[D])); two(C, 'g', 'b', g('cgbo') * L * (v['g'] - v['b']))
        if g('tox'):
            cx = 3.9 * 8.8541878128e-12 / g('tox') * g('w') * L; gm = g('gamma')
            if ov <= 0:
                u = ov + root * root + gm * root
                qg = cx * (u if u < 0 else gm * (-gm / 2 + math.sqrt(gm * gm / 4 + u)))
                two(C, 'g', 'b', s * qg)
            else:
                two(C, 'g', 'b', s * cx * gm * root)
                # the channel charge by integrating the square law's u(x) = gate drive along the channel:
                # u^2 falls linearly from ov^2 to u1^2; the drain gets the share x/L
                u1 = max(ov - vds, 0.0)
                e = u1 / ov
                tot = 2 / 3 * (1 + e + e * e) / (1 + e) * ov
                N = 2000   # x = 1 - t^2 takes the root's end singularity away
                sd = simpson(lambda t: math.sqrt(ov * ov - (ov * ov - u1 * u1) * (1 - t * t)) * (1 - t * t) * 2 * t, 0, 1, N)
                two(C, hi, 'g', -s * cx * sd); two(C, lo, 'g', -s * cx * (tot - sd))
        if rd: two(I, 'd', 'di', (v['d'] - v['di']) / rd)
        if rs: two(I, 's', 'si', (v['s'] - v['si']) / rs)
        return I, C
    return Dev(['d', 'g', 's', 'b'], (['di'] if rd else []) + (['si'] if rs else []), f)

def fet(p, T, mes):
    P = dict(area=1, type=1, vto=-2, beta=2.5e-3 if mes else 1e-4, b=.3, alpha=2, rd=0, rs=0, cgs=0, cgd=0, pb=1, IS=1e-14, fc=.5, vtotc=0, betatce=0, tnom=27); P['lambda'] = 0
    P.update(p); g = P.__getitem__; tn = g('tnom') + 273.15; s = g('type')
    def f(v, T):
        vt = K * T / Q; ar = g('area'); I = dict.fromkeys(v, 0.0); C = dict.fromkeys(v, 0.0)
        def two(D, a, b, x): D[a] += x; D[b] -= x
        D, S = ('di' if g('rd') else 'd'), ('si' if g('rs') else 's')
        n = {k: s * v[k] for k in v}
        hi, lo = (D, S) if n[D] >= n[S] else (S, D)
        vds, ov = n[hi] - n[lo], n['g'] - n[lo] - g('vto') - g('vtotc') * (T - tn)
        beta = ar * g('beta') * 1.01 ** (g('betatce') * (T - tn)); i = 0.0
        if ov > 0:
            if mes:
                i = beta * ov * ov / (1 + g('b') * ov)
                if vds < 3 / g('alpha'): i *= 1 - (1 - g('alpha') * vds / 3) ** 3
            else: i = beta * (vds * (2 * ov - vds) if vds < ov else ov * ov)
        two(I, hi, lo, s * i * (1 + g('lambda') * vds))
        Is = ar * g('IS') * math.exp((T / tn - 1) * 1.11 / vt); pb = pot(g('pb'), T, tn)
        vgs, vgd = n['g'] - n[S], n['g'] - n[D]
        for nd, vj in ((S, vgs), (D, vgd)): two(I, 'g', nd, s * (Is * math.expm1(vj / vt) + GMIN * vj))
        cs, cd = ar * cap(g('cgs'), .5, g('pb'), T, tn), ar * cap(g('cgd'), .5, g('pb'), T, tn)
        if mes:
            root = math.hypot(vgs - vgd, 1 / g('alpha')); a, b = (vgs + vgd + root) / 2, (vgs + vgd - root) / 2
            t0 = g('vto') + g('vtotc') * (T - tn); m = (a + t0 + math.hypot(a - t0, .2)) / 2
            lim = g('fc') * pb
            qs = cs * (2 * pb * (1 - math.sqrt(1 - min(m, lim) / pb)) + max(m - lim, 0) / math.sqrt(1 - g('fc'))); qd = cd * b
            k = (1 + (vgs - vgd) / root) / 2   # vgs - vgd = vds
            two(C, 'g', S, s * (k * qs + (1 - k) * qd)); two(C, 'g', D, s * ((1 - k) * qs + k * qd))
        else:
            two(C, 'g', S, s * cs * dep(vgs, pb, .5, g('fc'))); two(C, 'g', D, s * cd * dep(vgd, pb, .5, g('fc')))
        if g('rd'): two(I, 'd', 'di', (v['d'] - v['di']) * ar / g('rd'))
        if g('rs'): two(I, 's', 'si', (v['s'] - v['si']) * ar / g('rs'))
        return I, C
    return Dev(['d', 'g', 's'], (['di'] if P['rd'] else []) + (['si'] if P['rs'] else []), f)
MODELS = dict(diode=diode, bjt=bjt, mosfet=mosfet, jfet=lambda p, T: fet(p, T, False), mesfet=lambda p, T: fet(p, T, True))

num = lambda x: repr(float(x))
def spell(p): return ', '.join('.%s(%s)' % (k.lower(), num(v) if k != 'type' else str(v)) for k, v in p.items())
def case(name, kind, p, T, points, ac=None, drive=None, rtol=1e-8):
    """The current of every terminal at each bias, one step apart: the static current
    plus the charge that has entered over the step; with ac, the terminal admittances (one bias)."""
    d = MODELS[kind](p, T); t = d.term
    dt = 1e9 if d.inner else 1.0   # behind a resistance the charge would enter through the inner node: make it not matter
    print('//= %s %s -x verilog-a' % (name, 'run' if name.endswith('_p') else 'ok'))
    print('//! temp %r\n//! print none\n//! solve' % T)
    if ac:
        print('//! analysis ac')
        for f in ac:
            y = d.yred(points[0], T, f, drive)
            big = max(abs(x) for x in y.values())
            for n in t: print('//! acsol (I(x%s)) f=%r re=%s im=%s tol=%s' % (n, f, num(-y[n].real), num(-y[n].imag), num(big * 1e-7)))
    elif len(points) > 1: print('//! analysis tran\n//! time ' + ', '.join(num(k * dt) for k in range(len(points))))
    print('module m(p); inout p; electrical p, %s; integer k; real %s;' % (', '.join('x' + n for n in t), ', '.join('w' + n for n in t)))
    print('  %s #(%s) u(%s);' % (kind, spell(p), ', '.join('.%s(x%s)' % (n, n) for n in t)))
    print('  analog begin V(p) <+ 0; k = $abstime / %s;' % num(dt))
    for n in t:
        e = num(points[-1][n])
        for k in range(len(points) - 2, -1, -1): e = '(k == %d ? %s : %s)' % (k, num(points[k][n]), e)
        print('    V(x%s) <+ %s%s;' % (n, e, ' + ac_stim("ac", 1)' if ac and n == drive else ''))
    before = None
    for k, v in enumerate(points):
        s = d.solve(v, T); i, q = d.f(s, T)
        for n in t:
            want = i[n]
            if before is not None: want += (q[n] - before[n]) / dt
            tol = max(abs(want) * rtol, 1e-15)
            print('    if (k == %d) `C("%s%d", -I(x%s), %s, %s)' % (k, n, k, n, num(want), num(tol)))
        before = q
    print('  end\nendmodule\n')

def mirror(pts): return [{k: -x for k, x in p.items()} for p in pts]
def both(name, kind, p, T, pts, **kw):
    case(name + '_n', kind, p, T, pts, **kw)
    q = dict(p); q['type'] = -1
    if 'vto' in p and kind == 'mosfet': q['vto'] = -p['vto']
    case(name + '_p', kind, q, T, mirror(pts), **kw)
def pt(names, *v): return dict(zip(names, v))

if __name__ == '__main__':
    print('''//@ check: cases
// SPICE semiconductors (LRM Annex E, Table E.1) of stdlib/spice_primitives.vams against the
// textbook equations. GENERATED by tests/lrm/inputs/spice_ref.py, which states the equations a
// second time and solves them itself; do not edit.
`include "disciplines.vams"
`define C(n,g,w,t) $strobe("%s ok=%0d got=%.15g want=%.15g", n, (abs((g)-(w)) <= (t)) ? 1 : 0, (g), (w));
''')
    A = lambda *v: pt('ac', *v)
    full = dict(area=2, IS=3e-14, rs=5, n=1.2, tt=4e-9, cjo=2e-12, vj=.8, m=.4, eg=1.12, xti=3.2, fc=.4, bv=6, ibv=2e-3)
    case('diode_dc', 'diode', dict(area=2, IS=3e-14, n=1.2), 300.15, [A(.3, 0), A(.7, 0), A(0, .5), A(1, .35)])
    case('diode_dc_full', 'diode', full, 300.15, [A(.4, 0), A(.9, 0), A(-3, 0), A(-6, 0), A(-6.5, 0)], rtol=1e-7)
    case('diode_dc_hot', 'diode', full, 360, [A(.4, 0), A(.9, 0), A(-3, 0), A(-6.4, 0)], rtol=1e-7)
    case('diode_dc_tnom', 'diode', dict(full, tnom=60), 280, [A(.4, 0), A(.9, 0)], rtol=1e-7)
    case('diode_ac', 'diode', full, 300.15, [A(.75, 0)], ac=[1e3, 1e8], drive='a')
    case('diode_ac_rev', 'diode', full, 340, [A(-2, 0)], ac=[1e7], drive='a')
    case('diode_ac_fc', 'diode', dict(full, tt=0, rs=0), 340, [A(.6, 0)], ac=[1e9], drive='c')
    case('diode_charge', 'diode', dict(full, rs=0), 320, [A(-1, 0), A(.2, 0), A(.7, 0), A(.5, 0)])
    B = lambda *v: pt('cbes', *v)
    g = dict(IS=2e-16, bf=80, nf=1.01, vaf=50, ikf=.02, ise=1e-14, ne=1.6, br=3, nr=1.02, var=20, ikr=.03, isc=3e-14, nc=1.9)
    r = dict(rb=100, rbm=20, re=1, rc=10)
    q = dict(cje=3e-12, vje=.8, mje=.35, tf=3e-10, xtf=2, vtf=3, itf=.05, cjc=2e-12, vjc=.7, mjc=.4, xcjc=.6, tr=6e-9, cjs=2e-12, vjs=.6, mjs=.45, xtb=1.5, eg=1.13, xti=3.4)
    both('bjt_dc_simple', 'bjt', dict(IS=1e-16, bf=80), 300.15, [B(2, .7, 0, 0), B(.1, .7, 0, 0), B(-.6, .1, 0, -1), B(1, -.5, 0, 0)])
    both('bjt_dc_gp', 'bjt', dict(g, area=1.5), 300.15, [B(2, .7, 0, 0), B(5, .85, 0, 0), B(.05, .75, 0, 0), B(0, .7, .9, 0)])
    both('bjt_dc_full', 'bjt', dict(g, **r, **q), 300.15, [B(2, .75, 0, 0), B(5, .95, 0, 0), B(.1, .9, 0, 0)], rtol=1e-6)
    case('bjt_dc_irb', 'bjt', dict(g, rb=100, rbm=20, irb=1e-4), 300.15, [B(2, .8, 0, 0), B(3, 1, 0, 0)], rtol=1e-6)
    both('bjt_dc_hot', 'bjt', dict(g, **r, **q), 370, [B(2, .65, 0, 0), B(5, .8, 0, 0)], rtol=1e-6)
    for w in 'cb': both('bjt_ac_' + w, 'bjt', dict(g, **r, **q), 300.15, [B(2, .8, 0, -1)], ac=[1e3, 3e8], drive=w)
    case('bjt_ac_s', 'bjt', dict(g, **r, **q), 340, [B(2, .7, 0, -1)], ac=[1e8], drive='s')
    case('bjt_ac_sat', 'bjt', dict(g, **r, **q), 300.15, [B(.1, .85, 0, .3)], ac=[1e8], drive='b')
    both('bjt_charge', 'bjt', dict(g, **q), 300.15, [B(2, 0, 0, 0), B(2, .7, 0, 0), B(.2, .75, 0, 0), B(-.2, .3, 0, 0)], rtol=1e-6)
    M = lambda *v: pt('dgsb', *v)
    m = {'w': 2e-5, 'l': 2e-6, 'vto': .7, 'kp': 5e-5, 'gamma': .5, 'phi': .65, 'lambda': .03}
    e = dict(ad=4e-11, AS=5e-11, pd=2.4e-5, ps=2.8e-5, nrd=2, nrs=3, rsh=10, js=1e-3, cj=3e-4, mj=.45, cjsw=4e-10, mjsw=.3, pb=.85, cgso=3e-10, cgdo=2e-10, cgbo=4e-10, tox=2e-8, ld=2e-7)
    both('mos_dc', 'mosfet', m, 300.15, [M(3, 2, 0, 0), M(.5, 2, 0, 0), M(3, 2, 0, -2), M(3, .3, 0, 0), M(0, 2, 1, -1), M(2, 2, 0, .3), M(1, 3, 0, 1.4)])
    both('mos_dc_full', 'mosfet', dict(m, **e), 300.15, [M(3, 2, 0, 0), M(.3, 3, 0, -1), M(-1, 2, 0, -2)], rtol=1e-6)
    both('mos_dc_hot', 'mosfet', dict(m, **e), 360, [M(3, 2, 0, 0), M(.3, 3, 0, -1), M(3, .3, .8, .9)], rtol=1e-6)
    case('mos_dc_rdrs', 'mosfet', dict(m, rd=50, rs=70, IS=2e-15), 300.15, [M(3, 3, 0, 0), M(.2, 3, 0, 0)], rtol=1e-6)
    for w in 'dgsb': both('mos_ac_' + w, 'mosfet', dict(m, **e), 300.15, [M(3, 2, 0, -1)], ac=[1e3, 1e9], drive=w)
    for nm, b in (('lin', M(.4, 2.5, 0, -1)), ('rev', M(0, 2.5, .4, -1)), ('off', M(1, .3, 0, 0)), ('acc', M(1, -2, 0, 0))): case('mos_ac_' + nm, 'mosfet', dict(m, **e), 320, [b], ac=[1e9], drive='g')
    case('mos_ac_cbd', 'mosfet', dict(m, cbd=2e-14, cbs=3e-14, mj=.4), 300.15, [M(2, 1, 0, -1)], ac=[1e9], drive='b')
    both('mos_charge', 'mosfet', dict(m, **{k: x for k, x in e.items() if k != 'rsh'}), 300.15, [M(0, -2, 0, 0), M(1, .5, 0, 0), M(3, 2, 0, 0), M(.5, 3, 0, 0), M(0, 3, .5, 0), M(0, 1.5, 0, .4), M(0, 0, 0, .4)], rtol=1e-7)
    J = lambda *v: pt('dgs', *v)
    j = {'area': 2, 'vto': -2.2, 'beta': 1.3e-4, 'lambda': .01}
    jr = dict(rd=30, rs=20, cgs=3e-12, cgd=2e-12, pb=.9, IS=2e-14, fc=.45, vtotc=-2e-3, betatce=-.5)
    both('jfet_dc', 'jfet', j, 300.15, [J(5, 0, 0), J(1, -.5, 0), J(5, -3, 0), J(-1, -.5, 0), J(2, .6, 0)])
    both('jfet_dc_full', 'jfet', dict(j, **jr), 345, [J(5, 0, 0), J(.5, 0, 0), J(2, .6, 0)], rtol=1e-6)
    for w in 'dg': both('jfet_ac_' + w, 'jfet', dict(j, **jr), 300.15, [J(4, -.5, 0)], ac=[1e3, 1e8], drive=w)
    both('jfet_charge', 'jfet', dict(j, **{k: x for k, x in jr.items() if k[0] != 'r'}), 320, [J(5, -3, 0), J(1, 0, 0), J(0, .5, 0), J(2, -1, 0)], rtol=1e-7)
    z = {'area': 2, 'vto': -1.8, 'beta': 2e-3, 'b': .4, 'alpha': 2.3, 'lambda': .05}
    both('mesfet_dc', 'mesfet', z, 300.15, [J(5, 0, 0), J(.6, -.5, 0), J(5, -3, 0), J(-.6, -.5, 0), J(2, .5, 0)])
    both('mesfet_dc_full', 'mesfet', dict(z, **jr), 345, [J(5, 0, 0), J(.5, 0, 0)], rtol=1e-6)
    for w in 'dgs': both('mesfet_ac_' + w, 'mesfet', dict(z, **jr), 300.15, [J(2, -.5, 0)], ac=[1e3, 1e9], drive=w)
    case('mesfet_ac_lin', 'mesfet', dict(z, **jr), 300.15, [J(.2, .3, 0)], ac=[1e9], drive='g')
    both('mesfet_charge', 'mesfet', dict(z, **{k: x for k, x in jr.items() if k[0] != 'r'}), 300.15, [J(3, -3, 0), J(3, 0, 0), J(0, .5, 0), J(0, -.5, 2)], rtol=1e-7)
