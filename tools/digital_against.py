#!/usr/bin/env python3
"""Two builds of vera on the designs of a fuzz kind: transcript, exit status and dump have to be the same.

    tools/digital_against.py --ref OLD/vera --new NEW/vera KIND FROM TO [--exe] [--dump] [--keep DIR]

KIND is one of tools/digital_fuzz.py, `blocks` (tools/digital_rtl.py) or a tools/digital_KIND.py; FROM and TO are seeds.
Each design runs with `--run`, with the static schedule and without (VERA_DIG_PLAN=0); with --exe also as a program, which
gets the libraries beside its own vera: a build that was copied has to have them there. --dump adds a dump of everything.
This finds a changed order of events, which the reference model of the fuzzer does not say anything about.
"""
import argparse
import concurrent.futures
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import digital_fuzz  # noqa: E402


def design(kind, seed):
    if kind == "blocks":
        import digital_rtl
        watched = "obs-" if seed % 2 else ""
        return digital_rtl.source(f"{watched}mix:{seed}:{2 + seed % 15}:{60 + seed % 7 * 20}")[0]
    if kind == "designs":
        return digital_fuzz.Gen(seed).source()
    if kind in digital_fuzz.MODELLED:
        import verilog_model
        if kind == "exprs":
            return verilog_model.program(seed)[0]
        return verilog_model.Clocks(seed).program()[0] if kind == "clocks" else verilog_model.Races(seed).source()
    return __import__("digital_" + kind).source(seed)


def run(command, cwd, env):
    """Status, output, dump without its date and the name of the program, errors."""
    try:
        p = subprocess.run(["prlimit", "--as=3000000000"] + command, cwd=cwd, capture_output=True, timeout=90,
                           env={**os.environ, **env})
    except subprocess.TimeoutExpired:
        return "timeout", b"", b"", b""
    dump, path = b"", os.path.join(cwd, "d.vcd")
    if os.path.exists(path):
        with open(path, "rb") as f:
            dump = f.read().split(b"$end", 2)[-1]
        os.remove(path)
    return p.returncode, p.stdout, dump, p.stderr


def results(vera, cwd, exe):
    found = {}
    for plan in ("plan", "queue"):
        env = {} if plan == "plan" else {"VERA_DIG_PLAN": "0"}  # (when compiling, too: the image holds the plan)
        found[plan, "run"] = run([vera, "-w", "--run", "d.v"], cwd, env)
        if exe:
            built = run([vera, "-w", "--runtime-dir=" + os.path.dirname(vera), "-O0", "--emit=exe", "-o", "d", "d.v"],
                        cwd, env)
            found[plan, "exe"] = run(["./d"], cwd, env) if built[0] == 0 else built
    return found


def compare(a, seed):
    text = design(a.kind, seed)
    if a.dump and "$dumpvars" not in text:
        text = text.replace("module top;", 'module top; initial begin $dumpfile("d.vcd"); $dumpvars; end', 1)
    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "d.v"), "w") as f:
            f.write(text)
        old, new = results(a.ref, tmp, a.exe), results(a.new, tmp, a.exe)
    differ = [k for k in old if old[k][:3] != new[k][:3]]
    if not differ:
        return seed, "", old["plan", "run"][0]
    if a.keep:
        os.makedirs(a.keep, exist_ok=True)
        with open(os.path.join(a.keep, f"{a.kind}{seed}.v"), "w") as f:
            f.write(text)
    k = differ[0]
    x, y = (r[k][1].decode(errors="replace").splitlines() for r in (old, new))
    at = next((i for i, (p, q) in enumerate(zip(x, y)) if p != q), min(len(x), len(y)))
    line = lambda t: t[at][:90] if at < len(t) else ""
    return seed, (f"{[' '.join(d) for d in differ]} status {old[k][0]} {new[k][0]}, line {at + 1}: `{line(x)}` is now "
                  f"`{line(y)}` {new[k][3][:200]!r}"), 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", required=True)
    ap.add_argument("--new", required=True)
    ap.add_argument("--exe", action="store_true")
    ap.add_argument("--dump", action="store_true")
    ap.add_argument("--keep", help="where designs that differ are written")
    ap.add_argument("--jobs", type=int, default=2)
    ap.add_argument("kind")
    ap.add_argument("first", type=int)
    ap.add_argument("last", type=int)
    a = ap.parse_args()
    a.ref, a.new = os.path.abspath(a.ref), os.path.abspath(a.new)
    bad = odd = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for seed, why, status in pool.map(lambda s: compare(a, s), range(a.first, a.last + 1)):
            odd += status != 0
            if why:
                bad += 1
                print(a.kind, seed, why, flush=True)
    print(f"{a.kind} {a.first}..{a.last}: {a.last - a.first + 1} designs, {bad} differ, {odd} end with another status than 0 "
          "on both sides")
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
