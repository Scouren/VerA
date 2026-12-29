#!/usr/bin/env python3
"""Published compact models through vamsc, OpenVAF-reloaded and ngspice.

    tools/real_models.py --vamsc build/vamsc --ext <programs> --openvaf-src <checkout>
                         [--models psp103,bsim4] [--stages compile,devices,ngspice] [--tsv FILE] [--keep DIR]

Three stages, each skipped where its programs are missing:

  compile   every model with `vamsc --emit=osdi` and with openvaf-r, without extra flags
  devices   tools/osdi_compare.c on the two libraries: terminal currents, admittances, a
            time step, noise, op-vars and parameter defaults at random biases, temperatures,
            varied cards and every integer switch
  ngspice   both libraries in the same circuits: op, dc, ac, noise, transients; the largest
            deviation of the curves and the Newton iterations of each

The models are not part of vamsc: they are read where they are (--openvaf-src, --ext), and
everything written goes to --keep (default: <ext>/rm). docs/notes/real-models.md has the results.
Only the Python standard library is used.
"""
import argparse
import math
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


class Model:
    def __init__(self, name, source, kind, **o):
        self.name, self.source, self.kind = name, source, kind
        self.nodes = o.get("nodes", {"mos": 4, "bjt": 4, "diode": 2}.get(kind, 0))   # connected in ngspice
        self.vdd = o.get("vdd", 1.2)
        self.set = o.get("set", "")            # model parameters over the defaults (n type)
        self.pset = o.get("pset", None)        # what makes the p type (None: there is none)
        self.inst = o.get("inst", "")          # instance parameters
        self.cards = o.get("cards", [])        # (file below --ext, card) pairs for osdi_compare: n, p
        self.over = o.get("over", "")          # parameters over the cards
        self.span = o.get("span", self.vdd)
        self.extra = o.get("extra", "")        # more osdi_compare options
        self.connect = o.get("connect", 0)     # terminals connected in osdi_compare (0: all): without the thermal one, which a short to ground holds
        self.module = o.get("module", "")
        self.ro = o.get("ro", True)            # oscillators and chains make sense


T = "integration_tests/"
NG = "ngspice-47/"
# Their defaults depend on VERSION * 10 % 10, which openvaf-r takes as 0 where it is 5 (VERSION=2.5).
DDLT = " DDLTSLP=10 DDLTICT=0"
MODELS = [
    Model("asmhemt", T + "ASMHEMT/asmhemt.va", "mos", vdd=5.0, ro=False),
    Model("bsim3", T + "BSIM3/bsim3.va", "mos", set="l=0.18u w=2u", pset="type=-1", vdd=1.8,
          cards=[(NG + "tests/bsim3/nmos/parameters/nmosParameters", ""), (NG + "tests/bsim3/pmos/parameters/pmosParameters", "")]),
    Model("bsim4", T + "BSIM4/bsim4.va", "mos", over="rbodymod=0", set="type=1 l=0.1u w=1u", pset="type=-1",
          cards=[(NG + "tests/bsim4/nmos/parameters/nmosParameters", ""), (NG + "tests/bsim4/pmos/parameters/pmosParameters", "")]),
    Model("bsim6", T + "BSIM6/bsim6.va", "mos", inst="l=0.1u w=1u", set="type=1", pset="type=-1"),
    Model("bsimbulk", T + "BSIMBULK/bsimbulk.va", "mos", inst="l=0.1u w=1u", set="type=1", pset="type=-1",
          cards=[(NG + "examples/osdi/bsimbulk/Modelcards/model.l", "BSIMBULK_osdi_N"), (NG + "examples/osdi/bsimbulk/Modelcards/model.l", "BSIMBULK_osdi_P")]),
    Model("bsimcmg", T + "BSIMCMG/bsimcmg.va", "mos", inst="l=30n tfin=15n nfin=10", set="type=1", pset="type=0", vdd=1.0,
          cards=[(NG + "examples/osdi/bsimcmg/Modelcards/modelcard.nmos", ""), (NG + "examples/osdi/bsimcmg/Modelcards/modelcard.pmos", "")]),
    Model("bsimimg", T + "BSIMIMG/bsimimg.va", "mos", inst="l=50n w=1u", set="type=1", pset="type=-1", vdd=1.0),
    Model("bsimsoi", T + "BSIMSOI/bsimsoi.va", "mos", inst="l=0.15u w=1u", set="type=1", pset="type=-1", connect=4),
    Model("ekv", T + "EKV/ekv.va", "mos", set="type=1 l=0.5u w=5u", pset="type=-1", vdd=1.8),
    Model("ekv_longchannel", T + "EKV_LONGCHANNEL/ekv_longchannel.va", "mos", ro=False),
    Model("hisim2", T + "HiSIM2/hisim2.va", "mos", inst="l=0.1u w=1u", set="type=1", pset="type=-1"),
    Model("hisimhv", T + "HiSIMHV/hisimhv.va", "mos", inst="l=2u w=10u", set="type=1" + DDLT, pset="type=-1", vdd=5.0),
    Model("hisimhv_n4", T + "HiSIMHV/hisimhv_n4.va", "mos", inst="l=2u w=10u", set="type=1" + DDLT, pset="type=-1", vdd=5.0),
    Model("hisimhv_n5", T + "HiSIMHV/hisimhv_n5.va", "mos", inst="l=2u w=10u", set="type=1" + DDLT, pset="type=-1", vdd=5.0),
    Model("hisimsotb", T + "HiSIMSOTB/hisimsotb.va", "mos", inst="l=0.1u w=1u", set="type=1", pset="type=-1", vdd=1.0),
    Model("mvsg_cmc", T + "MVSG_CMC/mvsg_cmc.va", "mos", vdd=5.0, ro=False),
    Model("psp102", T + "PSP102/psp102.va", "mos", set="type=1 l=0.1u w=1u", pset="type=-1"),
    Model("psp102b", T + "PSP102/psp102b.va", "mos", set="type=1 l=0.1u w=1u", pset="type=-1"),
    Model("psp102e", T + "PSP102/psp102e.va", "mos", set="type=1", pset="type=-1"),
    Model("psp102_nqs", T + "PSP102/psp102_nqs.va", "mos", set="type=1 l=0.1u w=1u swnqs=5", pset="type=-1"),
    Model("psp103", T + "PSP103/psp103.va", "mos", inst="l=0.1u w=1u", set="type=1", pset="type=-1",
          cards=[(NG + "examples/osdi/psp103/Modelcards/psp103_nmos-2.mod", ""), (NG + "examples/osdi/psp103/Modelcards/psp103_pmos-2.mod", "")]),
    Model("psp103t", T + "PSP103/psp103t.va", "mos", inst="l=0.1u w=1u", set="type=1", pset="type=-1"),
    Model("psp103_nqs", T + "PSP103/psp103_nqs.va", "mos", inst="l=0.1u w=1u", set="type=1 swnqs=5", pset="type=-1"),
    Model("juncap200", T + "PSP103/juncap200.va", "diode", span=0.9),
    Model("diode", T + "DIODE/diode.va", "diode", set="is=1e-14 rs=5 cj0=1p", span=0.45),
    Model("diode_cmc", T + "DIODE_CMC/diode_cmc.va", "diode", span=0.5),
    Model("hicuml2", T + "HICUML2/hicuml2.va", "bjt", span=0.9, vdd=1.5,
          cards=[(NG + "tests/hicum2/npn/parameters/npnParameters", "")]),
    Model("bjt505", T + "MEXTRAM/bjt505.va", "bjt", span=0.9, vdd=1.5),
    Model("bjtd505", T + "MEXTRAM/bjtd505.va", "bjt", nodes=3, span=0.9, vdd=1.5),
    Model("bjtd505t", T + "MEXTRAM/bjtd505t.va", "bjt", nodes=3, span=0.9, vdd=1.5),
    Model("mextram", T + "MEXTRAM/mextram.va", "bjt", span=0.9, vdd=1.5),
    Model("ekv26_mod", "@ext/" + NG + "examples/osdi/EKV2.6/ekv26_mod.va", "mos", set="type=1 l=0.5u w=5u", pset="type=-1", vdd=1.8),
    Model("resistor_noise", "@ext/" + NG + "examples/osdi/noise/resistor.va", "diode", set="r=1k has_noise=1"),
    # small ones: the language rather than a device
    Model("amplifier", T + "AMPLIFIER/amplifier.va", "other"),
    Model("cccs", T + "CCCS/cccs.va", "other"),
    Model("vccs", T + "VCCS/vccs.va", "other"),
    Model("current_source", T + "CURRENT_SOURCE/current_source.va", "other"),
    Model("resistor", T + "RESISTOR/resistor.va", "diode", set="r=1k"),
    Model("math_intrinsics", T + "MATH_INTRINSICS/math_intrinsics.va", "other"),
    Model("strings", T + "STRINGS/strings.va", "other"),
    Model("vams2023_events", T + "VAMS2023_EVENTS/vams2023_events.va", "other"),
    Model("vams2023_event_funs", T + "VAMS2023_EVENT_FUNS/vams2023_event_funs.va", "other"),
    Model("vams2023_math", T + "VAMS2023_MATH/vams2023_math.va", "other"),
    Model("vams2023_rtoi", T + "VAMS2023_RTOI/vams2023_rtoi.va", "other"),
    Model("vams2023_string_fun", T + "VAMS2023_STRING_FUN/vams2023_string_fun.va", "other"),
    Model("vams2023_transition_tol", T + "VAMS2023_TRANSITION_TOL/vams2023_transition_tol.va", "other"),
]


# What openvaf-r 25.x does its own way, written so that it does what the model says; the copies go
# below --keep. docs/notes/real-models.md explains each.
REWRITES = [
    # $vt with the constants of 2010; vamsc and disciplines.vams have those of 2018
    (r"\$vt\b(?:\s*\(\s*([^()]*)\))?", lambda m: "(1.380649e-23/1.602176634e-19*(%s))" % (m.group(1) or "$temperature")),
    # limexp is linearised above a limit; here it is the exponential of LRM 4.5.13
    (r"\blimexp(?=\s*\()", lambda m: "exp"),
    # x + y - 0.5 * (2 * a + b) loses the subtraction (HiSIM2, HiSIM_HV)
    (r"0\.5e0\s*\*\s*\(\s*2\.0e0\s*\*\s*Ps0\s*\+\s*Pds\s*\)", lambda m: "(Ps0 + 0.5e0 * Pds)"),
]


def reference_source(source, keep):
    """The source for the reference compiler: a rewritten copy of its directory if REWRITES apply."""
    folder, hits, texts = os.path.dirname(source), 0, {}
    for name in sorted(os.listdir(folder)):
        path = os.path.join(folder, name)
        if not os.path.isfile(path) or os.path.getsize(path) > 1 << 23:
            continue
        with open(path, encoding="latin-1", newline="") as f:
            text = f.read()
        if name.endswith((".va", ".vh", ".inc", ".include", ".h", ".vams")):
            for pattern, to in REWRITES:
                text, n = re.subn(pattern, to, text)
                hits += n
        texts[name] = text
    if not hits:
        return source
    out = os.path.join(keep, "patched", os.path.basename(folder))
    os.makedirs(out, exist_ok=True)
    for name, text in texts.items():
        with open(os.path.join(out, name), "w", encoding="latin-1", newline="") as f:
            f.write(text)
    return os.path.join(out, os.path.basename(source))


def run(argv, timeout=900, cwd=None, env=None):
    try:
        p = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, cwd=cwd, env=env)
        return p.returncode, p.stdout.decode("latin-1")
    except subprocess.TimeoutExpired as e:
        return "timeout", (e.stdout or b"").decode("latin-1")


# ---- ngspice ------------------------------------------------------------------------------------------
# A circuit is a deck with @LIB@, and what it leaves in files `<analysis>.txt` (wrdata), one
# column per vector. Tight tolerances: what is compared is the solution, not the path to it; but
# not below what rounding leaves of a current next to a series resistance of milliohms.
OPTIONS = ".options reltol=1e-6 abstol=1e-12 vntol=1e-9 chgtol=1e-17 gmin=1e-12\n"
RING = ".options reltol=1e-4 abstol=1e-13 vntol=1e-7 chgtol=1e-16 gmin=1e-12\n"   # what is compared is the period


def deck(title, body, analyses, options=OPTIONS):
    control = "".join("%s\nwrdata %s %s\nrusage totiter\ndestroy all\n" % (a, f, v) for f, a, v in analyses)
    return "* %s\n%s%s.control\npre_osdi @LIB@\nset numdgt=15\nset wr_singlescale\n%s.endc\n.end\n" % (title, options, body, control)


def circuits(m, module):
    """(name, deck text) pairs for a model."""
    v = m.vdd
    out = []
    if m.kind == "mos":
        n = ".model mn %s %s\n" % (module, m.set)
        fet = lambda i, d, g, s, b, card: "n%s %s %s %s %s %s %s\n" % (i, d, g, s, b, card, m.inst)
        half = v / 2
        out.append(("curves", deck(m.name + " n", n + "vd d 0 %g\nvg g 0 %g\nvb b 0 0\n" % (v, half) + fet(1, "d", "g", "0", "b", "mn"),
                    [("op", "op", "i(vd) i(vg) i(vb)"),
                     ("dc_out", "dc vd %g %g %g vg 0 %g %g" % (-v / 4, v, v / 25, v, v / 4), "i(vd) i(vg) i(vb)"),
                     ("dc_gate", "dc vg %g %g %g vb %g 0 %g" % (-v / 2, v, v / 40, -v / 2, v / 2), "i(vd) i(vg) i(vb)")])))
        amp = n + "vdd dd 0 %g\nvg in 0 dc %g ac 1 sin(%g %g 1e8)\nrl dd out 2k\ncl out 0 5f\n" % (v, half, half, v / 10) + fet(1, "out", "in", "0", "0", "mn")
        out.append(("amplifier", deck(m.name + " amplifier", amp,
                    [("ac", "ac dec 5 1e3 1e12", "vr(out) vi(out)"), ("noise", "noise v(out) vg dec 5 1e1 1e10", "noise1.onoise_spectrum noise1.inoise_spectrum"),
                     ("tran_amp", "tran 2e-10 3e-8", "v(out) i(vg)")])))
        if m.ro and m.pset is not None:
            c = n + ".model mp %s %s %s\n" % (module, m.set, m.pset) + "vdd dd 0 %g\n" % v
            inv = lambda i, a, z: fet("n%d" % i, z, a, "0", "0", "mn") + fet("p%d" % i, z, a, "dd", "dd", "mp") + "c%d %s 0 2f\n" % (i, z)
            chain = c + "vin a0 0 pulse(0 %g 0.1n 20p 20p 1n 2n)\n" % v + "".join(inv(i, "a%d" % i, "a%d" % (i + 1)) for i in range(5))
            out.append(("inverters", deck(m.name + " inverter chain", chain,
                        [("dc_inv", "dc vin 0 %g %g" % (v, v / 60), "v(a1) v(a5) i(vdd)"), ("tran_inv", "tran 5p 3n", "v(a1) v(a5) i(vdd)")])))
            ring = c + "".join(inv(i, "a%d" % i, "a%d" % ((i + 1) % 5)) for i in range(5)) + ".ic v(a0)=0\n"
            out.append(("ring", deck(m.name + " ring oscillator", ring, [("tran_ring", "tran 5p 4n uic", "v(a0)")], RING)))
    elif m.kind == "bjt":
        q = ".model q %s %s\n" % (module, m.set)
        bjt = lambda i, c, b, e: "n%s %s %s %s %s q %s\n" % (i, c, b, e, "0" if m.nodes == 4 else "", m.inst)
        out.append(("curves", deck(m.name, q + "vc c 0 1\nvb b 0 0.75\n" + bjt(1, "c", "b", "0"),
                    [("op", "op", "i(vc) i(vb)"), ("dc_out", "dc vc 0 %g 0.05 vb 0.6 0.9 0.1" % v, "i(vc) i(vb)"), ("dc_gummel", "dc vb 0 0.95 0.02", "i(vc) i(vb)")])))
        amp = q + "vcc cc 0 %g\nvin in 0 dc 0 ac 1 sin(0 0.01 1e8)\ncin in b 10p\nrb cc b 50k\nrc cc out 500\ncl out 0 10f\n" % (v + 1) + bjt(1, "out", "b", "0")
        out.append(("amplifier", deck(m.name + " amplifier", amp,
                    [("ac", "ac dec 5 1e3 1e12", "vr(out) vi(out)"), ("noise", "noise v(out) vin dec 5 1e1 1e10", "noise1.onoise_spectrum noise1.inoise_spectrum"),
                     ("tran_amp", "tran 2e-10 3e-8", "v(out) v(b)")])))
        ecl = q + "vcc cc 0 2.5\n" + "".join(
            "rc%d cc y%d 400\n" % (i, i) + bjt("s%d" % i, "y%d" % i, "y%d" % ((i + 2) % 3), "t%d" % i) + bjt("r%d" % i, "cc", "ref", "t%d" % i) + "re%d t%d 0 1k\nc%d y%d 0 20f\n" % (i, i, i, i)
            for i in range(3)) + "vref ref 0 2.2\n.ic v(y0)=2.5\n"
        out.append(("ring", deck(m.name + " emitter-coupled ring", ecl, [("tran_ring", "tran 5p 3n uic", "v(y0)")], RING)))
    elif m.kind == "diode":
        d = ".model dm %s %s\n" % (module, m.set)
        out.append(("diode", deck(m.name, d + "vin a 0 dc 0.6 ac 1 sin(0 2 1e7)\nrs a k 100\nn1 k 0 dm %s\n" % m.inst,
                    [("op", "op", "v(k) i(vin)"), ("dc", "dc vin -2 1.2 0.02", "v(k) i(vin)"), ("ac", "ac dec 5 1e3 1e12", "vr(k) vi(k)"),
                     ("noise", "noise v(k) vin dec 5 1e1 1e10", "noise1.onoise_spectrum noise1.inoise_spectrum"), ("tran", "tran 1n 300n", "v(k) i(vin)")])))
    return out


def read_columns(path):
    rows = []
    try:
        with open(path) as f:
            for line in f:
                try:
                    rows.append([float(w) for w in line.split()])
                except ValueError:
                    pass
    except OSError:
        return None
    return rows or None


def period(rows):
    """The mean time between rising crossings of the middle, over the second half; 0: no oscillation."""
    late = [r for r in rows if r[0] > rows[-1][0] / 2]
    low, high = min(r[1] for r in late), max(r[1] for r in late)
    if high - low < 0.05:
        return 0.0
    middle, at = (low + high) / 2, []
    for p, q in zip(late, late[1:]):
        if p[1] < middle <= q[1]:
            at.append(p[0] + (q[0] - p[0]) * (middle - p[1]) / (q[1] - p[1]))
    return (at[-1] - at[0]) / (len(at) - 1) if len(at) > 1 else 0.0


def deviation(a, b):
    """The largest difference of two tables as a part of the column's range. Transients whose
    time points differ are compared at a's points by linear interpolation in b."""
    if not a or not b:
        return None
    if len(a[0]) != len(b[0]):
        return math.inf
    same = len(a) == len(b) and all(abs(x[0] - y[0]) <= 1e-9 * (abs(x[0]) + 1e-15) for x, y in zip(a, b))
    if not same:
        rows, k = [], 0
        for x in a:
            while k + 1 < len(b) - 1 and b[k + 1][0] < x[0]:
                k += 1
            p, q = b[k], b[min(k + 1, len(b) - 1)]
            t = 0.0 if q[0] == p[0] else (x[0] - p[0]) / (q[0] - p[0])
            rows.append([x[0]] + [u + (w - u) * t for u, w in zip(p[1:], q[1:])])
        b = rows
    worst = 0.0
    for c in range(1, len(a[0])):
        size = max(max(abs(r[c]) for r in a), max(abs(r[c]) for r in b), 1e-15)
        for x, y in zip(a, b):
            d = abs(x[c] - y[c])
            if d != d:
                return math.inf
            worst = max(worst, d / size)
    return worst


def ends(a, b):
    """Which of two curves stopped early: "" (neither), "vamsc", "reference"."""
    if not a or not b or abs(a[-1][0] - b[-1][0]) <= 1e-3 * abs(a[-1][0] - a[0][0]):
        return ""
    return "vamsc" if a[-1][0] < b[-1][0] else "reference"


def spice(ngspice, lib, text, work):
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    with open(os.path.join(work, "deck.cir"), "w") as f:
        f.write(text.replace("@LIB@", lib))
    status, log = run([ngspice, "-b", "deck.cir"], timeout=300, cwd=work)
    with open(os.path.join(work, "log"), "w") as f:
        f.write(log)
    names = re.findall(r"^wrdata (\S+)", text, re.M)
    iterations = [int(n) for n in re.findall(r"[Tt]otal iterations\s*=\s*(\d+)", log)]
    return status, {n: read_columns(os.path.join(work, n + ".data")) or read_columns(os.path.join(work, n)) for n in names}, iterations, log


def table(paths):
    """The runs of --tsv files as a Markdown table: `=` is no deviation above rounding."""
    rows = {}
    for path in paths.split(","):
        with open(path) as f:
            head = f.readline().rstrip("\n").split("\t")
            for line in f:
                r = dict(zip(head, line.rstrip("\n").split("\t")))
                rows.setdefault(r["model"], {}).update(r)
    groups = [("op", ["op"]), ("dc", ["dc", "dc_out", "dc_gate", "dc_gummel", "dc_inv"]), ("ac", ["ac"]), ("noise", ["noise"]), ("tran", ["tran", "tran_amp", "tran_inv", "tran_ring"])]
    print("| Model | compiles | warnings | I, T | Y | N | wrong Jacobians (ours : theirs) of points | " + " | ".join(g for g, _ in groups) + " | iterations (ours : theirs) |")
    print("|" + "---|" * (8 + len(groups)))
    for r in rows.values():
        parts = {k: (int(d), w) for k, d, w in re.findall(r"([IYTNLOP]):(\d+)/(\S+)", r.get("devices", ""))}
        def worst(kinds):
            found = [parts[k] for k in kinds if k in parts]
            bad = [w for d, w in found if d]
            return "-" if not found else max(bad, key=float) if bad else "="
        wrong = re.search(r"wrong Jacobian (\d+):(\d+)", r.get("devices", ""))
        cells = [r["model"], r.get("compile", "-"), r.get("warnings", ""), worst("IT"), worst("Y"), worst("N"), "%s : %s of %s" % (wrong.group(1), wrong.group(2), r["points"]) if wrong else "0" if parts else "-"]
        counts = [0, 0]
        for _, names in groups:
            seen = [re.match(r"(.*) \((\S+):(\S+)\)$", r[n]) for n in names if r.get(n)]
            for m in seen:
                if m and m.group(2) != "None" and m.group(3) != "None" and m.group(1)[0].isdigit():
                    counts[0] += int(m.group(2))
                    counts[1] += int(m.group(3))
            values = [m.group(1) for m in seen if m]
            numbers = [v for v in values if v[0].isdigit() or v == "inf"]
            words = sorted({v for v in values if v not in numbers})
            cells.append(", ".join(([max(numbers, key=float)] if numbers else []) + words) or "-")
        print("| " + " | ".join(cells + ["%d : %d" % tuple(counts) if counts[0] else "-"]) + " |")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--vamsc", default=os.path.join(ROOT, "build", "vamsc"))
    ap.add_argument("--ext", help="a directory with openvaf04/, openvaf05/, ngspice/ and ngspice-47/")
    ap.add_argument("--openvaf-src", help="a checkout of OpenVAF-reloaded: its integration_tests/ has the models")
    ap.add_argument("--reference", default="05", choices=["04", "05"], help="which openvaf-r")
    ap.add_argument("--models", default="")
    ap.add_argument("--stages", default="compile,devices,ngspice")
    ap.add_argument("--points", default="200")
    ap.add_argument("--vary", default="30", help="cards with varied parameters")
    ap.add_argument("--keep", default="")
    ap.add_argument("--tsv", default="")
    ap.add_argument("--from-tsv", default="", help="only print the table of docs/notes/real-models.md from earlier --tsv files (a later one overrides columns)")
    ap.add_argument("--flags", default="", help="more vamsc options")
    a = ap.parse_args()
    if a.from_tsv:
        return table(a.from_tsv)
    if not a.ext or not a.openvaf_src:
        ap.error("--ext and --openvaf-src are needed")
    keep = a.keep or os.path.join(a.ext, "rm")
    ours, theirs, work = os.path.join(keep, "ours"), os.path.join(keep, "v" + a.reference), os.path.join(keep, "work")
    theirs += "r"   # r: of the rewritten sources
    for d in (ours, theirs, work):
        os.makedirs(d, exist_ok=True)
    vamsc, openvaf, ngspice = os.path.abspath(a.vamsc), os.path.join(a.ext, "openvaf" + a.reference, "openvaf-r"), os.path.join(a.ext, "ngspice", "bin", "ngspice")
    stages = a.stages.split(",")
    wanted = [n for n in a.models.split(",") if n]
    unknown = set(wanted) - {m.name for m in MODELS}
    if unknown:
        sys.exit("real_models.py: no such model: " + ", ".join(sorted(unknown)))
    compare = os.path.join(work, "osdi_compare")
    if "devices" in stages:
        status, log = run(["cc", "-O2", "-I" + os.path.join(ROOT, "runtime"), os.path.join(HERE, "osdi_compare.c"), "-ldl", "-lm", "-o", compare])
        if status:
            sys.exit("real_models.py: osdi_compare.c does not build:\n" + log)
    rows, failed = [], 0
    for m in MODELS:
        if wanted and m.name not in wanted:
            continue
        source = os.path.join(a.ext, m.source[5:]) if m.source.startswith("@ext/") else os.path.join(a.openvaf_src, m.source)
        row = {"model": m.name}
        if not os.path.exists(source):
            print("%-24s missing: %s" % (m.name, source))
            continue
        mine, other = os.path.join(ours, m.name + ".osdi"), os.path.join(theirs, m.name + ".osdi")
        if "compile" in stages:
            if os.path.exists(mine):
                os.remove(mine)
            start = time.time()
            status, log = run([vamsc, "--emit=osdi", "--no-cache", "-o", mine, source] + a.flags.split())
            row["compile"] = "ok" if status == 0 and os.path.exists(mine) else "FAIL"
            row["seconds"] = "%.1f" % (time.time() - start)
            row["warnings"] = str(len(re.findall(r"^warning\[", log, re.M)))
            with open(mine + ".log", "w") as f:
                f.write(log)
            if row["compile"] == "FAIL":
                failed += 1
                print("%-24s %s" % (m.name, next((l for l in log.splitlines() if "error" in l), "exit %s" % status)))
            if not os.path.exists(other) and os.path.exists(openvaf):
                run([openvaf, "-o", other, reference_source(source, keep)])
        have = os.path.exists(mine) and os.path.exists(other)
        if "devices" in stages and have:
            argv = [compare, "--points", a.points, "--span", str(m.span), "--temps", "27,-40,125", "--vary", a.vary, "--rtol", "1e-8", "--switches"] + m.extra.split()
            if m.inst:
                argv += ["--inst", m.inst]
            if m.connect:
                argv += ["--connect", str(m.connect)]
            cards = [c for c in m.cards if os.path.exists(os.path.join(a.ext, c[0]))]
            for path, card in cards:
                argv += ["--card", os.path.join(a.ext, path) + (":" + card if card else "")]
            if m.over if cards else m.set:
                argv += ["--set", m.over if cards else m.set]
            status, log = run(argv + [mine, other])
            with open(os.path.join(work, m.name + ".devices"), "w") as f:
                f.write(log)
            parts = re.findall(r"^([IYTNLOP]) compared (\d+) differ (\d+) worst (\S+)$", log, re.M)
            row["devices"] = " ".join("%s:%s/%s" % (k, d, w) for k, n, d, w in parts) if parts else "exit %s" % status
            wrong = re.findall(r"^wrong Jacobian (\d+) (\d+)$", log, re.M)
            if wrong and wrong[0] != ("0", "0"):
                row["devices"] += " wrong Jacobian %s:%s" % wrong[0]
            row["points"] = (re.findall(r"^points (\d+)", log, re.M) or ["0"])[0]
            failed += status != 0
        if "ngspice" in stages and have and os.path.exists(ngspice) and m.kind != "other":
            module = run(["nm", "-D", mine])[1] and descriptor_name(mine)
            for name, text in circuits(m, module):
                got = []
                for side, lib in (("a", mine), ("b", other)):
                    got.append(spice(ngspice, lib, text, os.path.join(work, "%s.%s.%s" % (m.name, name, side))))
                for i, f in enumerate(re.findall(r"^wrdata (\S+)", text, re.M)):
                    curves = [g[1][f] for g in got]
                    if f == "tran_ring" and all(curves):
                        p, q = period(curves[0]), period(curves[1])
                        d = abs(p - q) / max(p, q) if p and q else 0.0 if p == q else math.inf
                    else:
                        d = deviation(*curves)
                    early = ends(*curves)
                    its = [g[2][i] if i < len(g[2]) else None for g in got]
                    if d is None:
                        state = "-" if got[0][1][f] is None and got[1][1][f] is None else "only %s" % ("reference" if got[0][1][f] is None else "vamsc")
                        failed += state != "-"
                    elif early:
                        state = "%s stops" % early
                        failed += 1
                    else:
                        state = "%.1e" % d
                        failed += d > 1e-3
                    row[f] = "%s (%s:%s)" % (state, its[0], its[1])
        rows.append(row)
        print("%-24s %s" % (m.name, "  ".join("%s=%s" % (k, v) for k, v in row.items() if k != "model")), flush=True)
    if a.tsv:
        columns = []
        for r in rows:
            columns += [k for k in r if k not in columns]
        with open(a.tsv, "w") as f:
            f.write("\t".join(columns) + "\n")
            for r in rows:
                f.write("\t".join(r.get(c, "") for c in columns) + "\n")
    print("%d models, %d findings" % (len(rows), failed))
    return 1 if failed else 0


def descriptor_name(lib):
    """The first descriptor's name, read by a process of its own (ctypes loads the library)."""
    code = ("import ctypes,sys;ctypes.CDLL('libm.so.6',ctypes.RTLD_GLOBAL);l=ctypes.CDLL(sys.argv[1]);"
            "print(ctypes.c_char_p.in_dll(l,'OSDI_DESCRIPTORS').value.decode())")
    return run([sys.executable, "-I", "-c", code, lib])[1].strip()


if __name__ == "__main__":
    sys.exit(main())
