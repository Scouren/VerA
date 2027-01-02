#!/usr/bin/env python3
"""Random mixed designs: the device and the digital file of --emit=core must do in a simulator what `vera --run` does.

    tools/mixed_fuzz.py --vera build/vera [--seeds 1..100] [--keep DIR] [-j N] [--cc "zig cc"]

A design is a module without ports: ramps (a current into a capacitance), slew, transition and sums of them, which digital values steer;
levels of them that a digital block answers; digital events in the analog block; timers, last_crossing and counters. All voltages are
straight lines between events, so that both sides have them exactly, whatever their steps. tests/host/mixed_host.c is the simulator. A
voltage may differ in its last digit, and behind an event that one of them has a tick later nothing is compared.
(About once in a thousand designs a crossing lies within some femtoseconds of the middle between two ticks or of a tick, and the two sides
take it to different ones: look at the times before you look for a fault.)
Exit status 1 and the seeds when a design differs.
"""
import argparse, concurrent.futures, os, random, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def source(seed):
    r = random.Random(seed)
    nodes, decl, analog, digital, regs = [], [], [], [], []
    num = lambda a, b: f"{r.uniform(a, b):.4f}"
    for k in range(r.randint(2, 5)):
        regs.append(f"s{k}")
        first = f"#{r.randint(1, 9000) / 1000:.3f} " if r.random() < .5 else ""
        digital.append(f"  reg s{k} = {r.randint(0, 1)}; initial begin {first}forever #{r.randint(1500, 15000) / 1000:.3f} s{k} = ~s{k}; end")
    reg = lambda: r.choice(regs)
    for k in range(r.randint(2, 4)):
        n = f"a{k}"
        kind = r.choice(["ramp", "ramp", "slew", "transition", "sum"] if nodes else ["ramp", "slew", "transition"])
        level = f"({reg()} ? {num(-2, 2)} : {num(-2, 2)})"
        if kind == "ramp":   # (a capacitance that changes, too: the two forms differ where it does)
            c = f"({reg()} ? 1p : {num(.5, 3)}p)" if r.random() < .5 else "1p"
            form = f"{c} * ddt(V({n}))" if r.random() < .6 else f"ddt({c} * V({n}))"
            analog.append(f"I({n}) <+ {form} + (analysis(\"static\") ? V({n}) : {level} * 1m);")
        elif kind == "slew":
            analog.append(f"V({n}) <+ slew({level}, {num(.1, 2)}e9, -{num(.1, 2)}e9);")
        elif kind == "transition":
            analog.append(f"V({n}) <+ transition({level}, {r.choice(['0', num(.1, 1) + 'n'])}, {num(.2, 3)}n, {num(.2, 3)}n);")
        else:
            analog.append(f"V({n}) <+ {num(-1, 1)} * V({r.choice(nodes)}) + {num(-1, 1)} * V({r.choice(nodes)}) + {level};")
        nodes.append(n)
    shown = [f"V({n})" for n in nodes]
    event = lambda: f"cross(V({r.choice(nodes)}) - {num(-1, 1)}, {r.choice(['0', '1', '-1'])}, 1e-17, 1e-12)"
    for k in range(r.randint(1, 3)):        # a level that the digital half answers
        decl.append(f"integer n{k};")
        answer = f"s{r.randrange(len(regs))}"
        digital.append(f"  initial n{k} = 0;\n  always @({event()}) begin n{k} = n{k} + 1; {answer} = {r.choice(['~' + answer, '0', '1'])}; $display(\"%0t event {k} %0d\", $realtime, n{k}); end")
    for k in range(r.randint(1, 3)):        # and what the analog half keeps
        kind = r.choice(["cross", "digital", "timer"] + ["last"] * ("slew" not in " ".join(analog)))
        decl.append(f"{'real' if kind in ('digital', 'last') else 'integer'} k{k};")
        if kind == "cross":
            analog.append(f"@({event()}) k{k} = k{k} + 1;")
        elif kind == "digital":
            analog.append(f"@({r.choice(['posedge ', 'negedge ', ''])}{reg()}) k{k} = V({r.choice(nodes)});")
        elif kind == "timer":
            analog.append(f"@(timer({num(1, 5)}n, {num(2, 8)}n)) k{k} = k{k} + 1;")
        else:
            # (an interpolation between two points: exact where every corner of the waveform is one, and a slew does not ask for its own)
            analog.append(f"k{k} = last_crossing(V({r.choice(nodes)}) - {num(-1, 1)}, {r.choice(['1', '-1', '0'])}) * 1e9;")
        shown.append(f"1.0 * k{k}")
    r.shuffle(analog)
    look = r.randint(700, 5000) / 1000
    digital.append(f"  always #{look:.3f} $display(\"%0t{' %.3f' * len(shown)}\", $realtime, {', '.join(shown)});")
    return ("`timescale 1ns/1ps\n" + "`include \"disciplines.vams\"\nmodule m;\n  electrical " + ", ".join(nodes) + ";\n  " + " ".join(decl) + "\n" +
            "\n".join(digital) + "\n  initial $timeformat(-12, 0, \"\", 0);\n  analog begin\n    " + "\n    ".join(analog) + "\n  end\nendmodule\n//! print none\n//! time 0, 10p, 60n\n//! solve\n").replace("%0t", "%t")


def alike(a, b):
    """Two transcripts, by their numbers, up to an event that one of them has a tick later: what half a tick decides goes another way then."""
    a, b = a.splitlines(), b.splitlines()
    for i, (p, q) in enumerate(zip(a, b)):
        x, y = p.split(), q.split()
        if "event" in x and x[1:] == y[1:] and abs(float(x[0]) - float(y[0])) == 1:
            return ""
        number = re.compile(r"-?[\d.]+")
        if len(x) != len(y) or x[0] != y[0] or not all(u == v or ("event" not in x and number.fullmatch(u) and number.fullmatch(v) and abs(float(u) - float(v)) <= .0035) for u, v in zip(x, y)):
            return f"line {i + 1}: `{p}`, the simulator `{q}`"
    return "" if len(a) == len(b) else f"{len(a)} lines, the simulator {len(b)}"


def one(job):
    seed, vera, cc, keep = job
    with tempfile.TemporaryDirectory() as t:
        open(os.path.join(t, "m.vams"), "w").write(source(seed))

        def run(*cmd, seconds=20):
            try:
                p = subprocess.run(cmd, cwd=t, capture_output=True, text=True, timeout=seconds)
                return p.returncode, p.stdout, p.stderr
            except subprocess.TimeoutExpired:
                return 124, "", f"{cmd[0]} does not end"
        a = run(vera, "-w", "--run", "m.vams")
        if a[0]:
            return seed, "refused", (a[1] + a[2])[:200]
        for name, more in (("a", []), ("d", ["--digital"]), ("s", ["--messages"])):
            p = run(vera, "-w", "--emit=core", "--name=dut", *more, "-o", name + ".ll", "m.vams")
            if p[0]:
                return seed, "DIFFERS", p[2][:300]
        p = run(*cc, "-w", "-O1", "-I", ROOT + "/runtime", "-o", "host", "-x", "c", ROOT + "/tests/host/mixed_host.c", "-x", "none", "a.ll", "d.ll", "s.ll", os.path.dirname(vera) + "/libvamscore.a", "-lm", seconds=300)
        if p[0]:
            return seed, "DIFFERS", p[2][:300]
        b = run("./host", "60e-9", "1e-9")
        why = f"the simulator ends with {b[0]}: {(b[1].splitlines() or [''])[-1]}{b[2][:100]}" if b[0] else alike(a[1], b[1])
        if why and keep:
            os.makedirs(keep, exist_ok=True)
            open(os.path.join(keep, f"{seed}.vams"), "w").write(source(seed))
        return seed, "DIFFERS" if why else "same", why


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vera", required=True)
    ap.add_argument("--seeds", default="1..60")
    ap.add_argument("--keep", default="")
    ap.add_argument("-j", type=int, default=2)
    ap.add_argument("--cc", default="clang", help="a compiler that reads LLVM IR")
    a = ap.parse_args()
    lo, hi = (a.seeds.split("..") + [a.seeds])[:2]
    count, bad = {}, 0
    with concurrent.futures.ThreadPoolExecutor(a.j) as ex:
        for seed, verdict, text in ex.map(one, [(s, os.path.abspath(a.vera), a.cc.split(), a.keep) for s in range(int(lo), int(hi) + 1)]):
            count[verdict] = count.get(verdict, 0) + 1
            if verdict != "same":
                print(f"seed {seed}: {verdict}: {text}")
            bad += verdict == "DIFFERS"
    print("mixed fuzz: " + ", ".join(f"{n} {v}" for v, n in sorted(count.items())))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
