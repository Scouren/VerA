#!/usr/bin/env python3
"""Instructions that a step of the designs in tests/bench/events takes (valgrind), and where they go.

    tools/digital_count.py VAMSC [--run] [--queue] [--top N] [--short A --long B] [design...]

A design runs for A and for B steps; the difference, by step, leaves the start out. --run: by `vamsc --run`, else as a
program with the libraries beside VAMSC; --queue: without the static schedule; --top: the N functions that take most.
tools/digital_speed.py compares such counts with a baseline; this one is for looking.
"""
import argparse
import collections
import glob
import os
import re
import subprocess
import tempfile

DESIGNS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tests", "bench", "events")


def functions(a, tmp, design, steps):
    """Instructions by function."""
    env = {**os.environ, **({"VAMSC_DIG_PLAN": "0"} if a.queue else {})}
    source, program, counts = (os.path.join(tmp, "d" + end) for end in (".v", "", ".cg"))
    with open(os.path.join(DESIGNS, design + ".v")) as f, open(source, "w") as g:
        g.write(f"`define N {steps}\n" + f.read())
    command = [a.vamsc, "-w", "--run", source]
    if not a.run:
        subprocess.run([a.vamsc, "-w", "--runtime-dir=" + os.path.dirname(a.vamsc), "--emit=exe",
                        "--target-cpu=x86-64-v3", "-o", program, source], check=True, env=env)
        command = [program]
    subprocess.run(["valgrind", "--tool=callgrind", "--callgrind-out-file=" + counts] + command, check=True,
                   capture_output=True, env=env, cwd=tmp)
    text = subprocess.run(["callgrind_annotate", "--threshold=100", counts], check=True, capture_output=True,
                          text=True).stdout
    found = collections.Counter()
    for line in text.splitlines():
        m = re.match(r"\s*([\d,]+) \([^)]*\)\s+(.*)", line)
        if not m:
            continue
        name = re.sub(r"\s*\[[^\[]*\]$", "", m[2]).split(":", 1)[-1].replace("(anonymous namespace)::", "")
        name = "total" if "PROGRAM TOTALS" in name else re.sub(r"\(.*", "", name.replace("vams::", ""))
        found[name] += int(m[1].replace(",", ""))
    return found


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vamsc", type=os.path.abspath)
    ap.add_argument("--run", action="store_true")
    ap.add_argument("--queue", action="store_true")
    ap.add_argument("--top", type=int, default=0)
    ap.add_argument("--short", type=int, default=10)
    ap.add_argument("--long", type=int, default=30)
    ap.add_argument("designs", nargs="*")
    a = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        for d in a.designs or sorted(os.path.basename(f)[:-2] for f in glob.glob(os.path.join(DESIGNS, "*.v"))):
            more = functions(a, tmp, d, a.long)
            more.subtract(functions(a, tmp, d, a.short))
            steps = a.long - a.short
            print(f"{d:12} {more.pop('total') / steps:12.0f} instructions a step", flush=True)
            for name, count in more.most_common(a.top):
                print(f"  {count / steps:12.0f}  {name[:110]}")


if __name__ == "__main__":
    main()
