#!/usr/bin/env python3
"""Instructions that compiled digital programs execute (valgrind), against a baseline.

    tools/digital_speed.py --build build                 # fails when a design needs over 4 % more
    tools/digital_speed.py --build build --write-baseline

The program of 2010 cycles must also print what `vamsc --run` prints.

Two counts per design of `vamsc-bench --source dig-...`: `start`, a run of 10 cycles, and `cycles`,
what 2000 more cost. A count is the same whatever the machine is doing; the target CPU is fixed.
Another version of LLVM gives other counts, so the baseline is that of the build's type and version:
tests/bench/digital-<type>-llvm<version>.txt.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

DESIGNS = ["lfsr:512", "cpu:1", "cpu:16", "fifo:16", "gates:16", "small:16", "soc:1",
           "obs-lfsr:512", "obs-cpu:1", "obs-gates:16", "drv-cpu:16",
           "rv32:1", "obs-rv32:1", "mix:1:20"]   # tools/digital_rtl.py
# Designs nobody tuned the compiler for (tools/digital_untuned.py): one of each cause that kept them out of the kernels.
UNTUNED = ["obs-ooo:8", "obs-noc:2", "obs-xbar:4:64", "obs-func:4", "obs-fir:8", "obs-rom:64", "obs-idle:8", "obs-chk:4", "log-chk:4:1", "obs-tri:8", "obs-latch:8"]
WRONG = []   # designs whose program printed something else than --run


def count(build, tmp, design, cycles):
    v, exe = os.path.join(tmp, "d.v"), os.path.join(tmp, "d")
    with open(v, "w") as f:
        if design in UNTUNED or design.removeprefix("obs-").startswith(("rv32", "mix")):
            source = [sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "digital_rtl.py"), f"{design}:{cycles}"]
        else:
            source = [build + "/vamsc-bench", "--source", f"dig-{design}:{cycles}"]
        subprocess.run(source, check=True, stdout=f)
    subprocess.run([build + "/vamsc", "-w", "--emit=exe", "--target-cpu=x86-64-v3", "-o", exe, v], check=True, capture_output=True)
    env = {k: x for k, x in os.environ.items() if not k.startswith("VAMSC_DIG_")}
    r = subprocess.run(["valgrind", "--tool=callgrind", "--callgrind-out-file=/dev/null", exe], check=True, capture_output=True, text=True, env=env)
    if cycles > 10:   # the large designs beside the reference, once
        want = subprocess.run([build + "/vamsc", "-w", "--run", v], check=True, capture_output=True, text=True, env=env).stdout
        if r.stdout != want:
            print(f"  {design}: the program does not print what --run prints ({len(r.stdout)} and {len(want)} characters)  WRONG")
            WRONG.append(design)
    return int(re.search(r"Collected : (\d+)", r.stderr).group(1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--write-baseline", action="store_true")
    a = ap.parse_args()
    if not shutil.which("valgrind"):
        print("skipped: no valgrind")
        return 0
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    kind, llvm = "Release", "0"
    cache = os.path.join(a.build, "CMakeCache.txt")
    if os.path.exists(cache):
        text = open(cache).read()
        m = re.search(r"^CMAKE_BUILD_TYPE:\w+=(\w+)", text, re.M)
        kind = m.group(1) if m else kind
        m = re.search(r"^VAMS_LLVM_LIBRARY_MAJOR:\w+=(\d+)", text, re.M)
        llvm = m.group(1) if m else llvm
    path = os.path.join(root, "tests", "bench", f"digital-{kind}-llvm{llvm}.txt")
    if not a.write_baseline and not os.path.exists(path):
        print(f"digital speed: skipped, no baseline for {kind} with LLVM {llvm} ({os.path.relpath(path, root)}): --write-baseline records one")
        return 0
    now = {}
    with tempfile.TemporaryDirectory() as tmp:
        for d in DESIGNS + UNTUNED:
            start = count(a.build, tmp, d, 10)
            now[f"start {d}"] = start
            now[f"cycles {d}"] = count(a.build, tmp, d, 2010) - start
    if WRONG:
        return 1
    if a.write_baseline:
        with open(path, "w") as f:
            f.write("# instructions of compiled digital programs, written by tools/digital_speed.py --write-baseline\n")
            f.writelines(f"{k} {n}\n" for k, n in now.items())
        return 0
    old = {k: int(n) for k, n in (l.rsplit(" ", 1) for l in open(path) if not l.startswith("#"))}
    bad = 0
    for k, n in now.items():
        was = old.get(k)
        if was is None:   # written with another build's: --write-baseline there
            print(f"  {k:24} {n}, not in the baseline")
            continue
        worse = n > was * 1.04 + 2000
        bad += worse
        if worse or n < was * 0.96 - 2000:
            print(f"  {k:24} {was} -> {n}{'  WORSE' if worse else ''}")
    print(f"digital speed: {len(now)} counts, {bad} worse")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
