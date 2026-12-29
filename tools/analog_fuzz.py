#!/usr/bin/env python3
"""Random ladders of resistors, capacitors, inductors and diodes behind a stepped, a sine or a pulsed source, with a
timer, a crossing or branches on constants and on the bias in some: the compiled program prints what `vamsc --run` prints, without step control and with it,
and a run with reltol 1e-3 is within 100 reltol of one with 1e-6 at the declared times.

    tools/analog_fuzz.py --vamsc build-dev/vamsc --seeds 1..20
"""
import argparse, math, os, random, subprocess, sys, tempfile


def design(seed):
    r = random.Random(seed)
    n = r.randint(2, 6)
    tau = 10 ** r.uniform(-9, -5)
    end = tau * r.uniform(3, 12)
    nets = ["n%d" % k for k in range(n)]
    lines, extra = [], []
    kind = r.choice(["step", "sine", "pulse"])
    if kind == "step":
        lines.append("V(n0, g) <+ $abstime > 0 ? 1.0 : 0.0;")
    elif kind == "sine":
        lines.append("V(n0, g) <+ %.6g * sin(%.6g * $abstime);" % (r.uniform(0.5, 3), 6.283185307 * r.uniform(1, 4) / end))
    else:
        extra += ["integer on;"]
        lines.append("@(timer(%.6g, %.6g)) on = !on;" % (end * r.uniform(0.02, 0.1), end * r.uniform(0.15, 0.4)))
        lines.append("V(n0, g) <+ transition(on ? 1.5 : 0.0, 0, %.6g);" % (end * r.uniform(1e-4, 1e-2)))
    for a, b in zip(nets, nets[1:]):
        res = 10 ** r.uniform(2, 4)
        what = r.random()
        if what < 0.55:
            lines.append("I(%s, %s) <+ V(%s, %s) / %.6g;" % (a, b, a, b, res))
        elif what < 0.8:   # an inductor and its resistor in one branch
            lines.append("V(%s, %s) <+ %.6g * I(%s, %s) + ddt(%.6g * I(%s, %s));" % (a, b, res, a, b, res * tau * r.uniform(0.05, 0.5), a, b))
        else:
            lines.append("I(%s, %s) <+ 1e-14 * (limexp(V(%s, %s) / 0.02585) - 1.0) + 1e-9 * V(%s, %s);" % (a, b, a, b, a, b))
        lines.append("I(%s, g) <+ ddt(%.6g * V(%s, g)) + V(%s, g) / %.6g;" % (b, tau / res * r.uniform(0.1, 1), b, b, res * r.uniform(5, 50)))
    if r.random() < 0.5:   # a branch on a constant beside one on the bias, and after them what the bias's arm computed
        x, at, unit = "V(%s, g)" % r.choice(nets[1:]), r.uniform(0.05, 0.4), r.uniform(1e-6, 1e-5)
        extra.append("real clipped;")
        arms = ("tanh(%s)" % x, "(%s ? %s : %.17g)" % (r.choice(["0.6 > 0.6", "1 == 2"]), x, math.tanh(at)))
        lines.append("clipped = %s > %.17g ? %s : %s;" % ((x, at) + arms))
        node = x[2:x.index(",")]
        lines.append("I(%s, g) <+ %.6g * clipped;" % (node, unit))
        lines.append("I(%s, g) <+ %.6g * tanh(%s) + ddt(%.6g * tanh(%s));" % (node, unit, x, unit * tau, x))
    last = nets[-1]
    if r.random() < 0.3:
        extra.append("real held;")
        lines.append("held = idt(V(%s, g), 0.0);" % last)
        lines.append("I(%s, g) <+ %.6g * held;" % (last, 1e-3 / tau / 10))
    if r.random() < 0.4:
        extra.append("integer hits;")
        lines.append("@(cross(V(%s, g) - %.6g, +1%s)) hits = hits + 1;" % (last, r.uniform(0.05, 0.4), r.choice(["", ", %.3g" % (tau * 1e-3)])))
    shown = ", ".join("V(%s)" % x for x in nets)
    times = ", ".join("%.12g" % (end * k / 8) for k in range(9))
    body = "\n    ".join(lines)
    return """//! solve
//! print none
//! time %s
%%s
`include "disciplines.vams"
module fuzz();
  electrical %s, g;
  ground g;
  %s
  analog begin
    %s
    $strobe("P %%.17g%s", $abstime, %s);
  end
endmodule
""" % (times, ", ".join(nets), "\n  ".join(extra), body, " %.17g" * n, shown), [float(t) for t in times.split(",")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--vamsc", required=True)
    ap.add_argument("--seeds", default="1..20")
    ap.add_argument("--keep", help="keep the sources of failures here")
    a = ap.parse_args()
    lo, hi = a.seeds.split("..")
    bad = 0
    with tempfile.TemporaryDirectory() as d:
        for seed in range(int(lo), int(hi) + 1):
            text, times = design(seed)
            why, at = [], {}
            for name, directive in (("off", ""), ("on", "//! tolerance"), ("fine", "//! tolerance reltol=1e-6")):
                src, exe = os.path.join(d, name + ".va"), os.path.join(d, "prog")
                with open(src, "w") as f:
                    f.write(text.replace("%s", directive, 1))
                run = subprocess.run([a.vamsc, "-w", "--run", src], capture_output=True, text=True, timeout=300)
                if name != "fine":
                    subprocess.run([a.vamsc, "-w", "--no-cache", "--emit=exe", "-o", exe, src], check=True, timeout=300)
                    out = subprocess.run([exe], capture_output=True, text=True, timeout=300)
                    if out.stdout != run.stdout or out.returncode != run.returncode:
                        why.append("%s: the program differs from --run" % name)
                rows = {}
                for line in run.stdout.splitlines():
                    if line.startswith("P "):
                        v = [float(x) for x in line.split()[1:]]
                        rows[v[0]] = v[1:]
                if run.returncode != 0 and name != "off":
                    why.append("%s: status %d: %s" % (name, run.returncode, run.stdout[-200:]))
                at[name] = rows
            scale = max([1e-3] + [abs(x) for v in at["fine"].values() for x in v])
            for t in times:
                p, q = at["on"].get(t), at["fine"].get(t)
                if p is None or q is None:
                    why.append("no point at %g" % t)
                    continue
                e = max(abs(x - y) for x, y in zip(p, q))
                if e > 0.1 * scale:
                    why.append("t = %g: %.3g between reltol 1e-3 and 1e-6 (scale %.3g)" % (t, e, scale))
            if why:
                bad += 1
                print("seed %d: %s" % (seed, "; ".join(why[:3])))
                if a.keep:
                    os.makedirs(a.keep, exist_ok=True)
                    with open(os.path.join(a.keep, "%d.va" % seed), "w") as f:
                        f.write(text.replace("%s", "//! tolerance", 1))
    print("analog_fuzz: %d seeds, %d bad" % (int(hi) - int(lo) + 1, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
