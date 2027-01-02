#!/usr/bin/env python3
"""Instructions that compiled programs execute (valgrind), against a baseline: digital designs, and transients.

    tools/digital_speed.py --build build                 # fails when a design needs over 4 % more
    tools/digital_speed.py --build build --write-baseline

The program of 2010 cycles must also print, and dump, what `vera --run` does.

Two counts per design of `vera-bench --source dig-...`: `start`, a run of 10 cycles, and `cycles`,
what 2000 more cost; `events`: 50 steps of the netlists and benches in tests/bench/events, on the event queue alone. For the transients below: points of the runner instead of cycles. A count is the same whatever the machine is doing; the target CPU is fixed.
Another version of LLVM gives other counts, so the baseline is that of the build's type and version:
tests/bench/digital-<type>-llvm<version>.txt.
"""
import argparse
import concurrent.futures
import math
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

DESIGNS = ["lfsr:512", "cpu:1", "cpu:16", "fifo:16", "gates:16", "small:16", "soc:1",
           "obs-lfsr:512", "obs-cpu:1", "obs-gates:16", "drv-cpu:16",
           "rv32:1", "obs-rv32:1", "mix:1:20",   # tools/digital_rtl.py
           "pli-rv32:1"]   # with --vpi-access=full, and no application that is called: the run of an ordinary program
# Designs nobody tuned the compiler for (tools/digital_untuned.py): one of each cause that kept them out of the kernels.
UNTUNED = ["obs-ooo:8", "obs-noc:2", "obs-xbar:4:64", "obs-func:4", "obs-fir:8", "obs-rom:64", "obs-idle:8", "obs-chk:4", "log-chk:4:1", "obs-tri:8", "obs-latch:8", "obs-cells:24",
           "obs-noc:6"]   # (more than 100,000 instructions in one part: it has to be cut finer)
# What a line of $display costs, and a value change dump of everything (src/dig/display.cpp, dump_values.cpp).
OUTPUT = ["log-fir:16", "vcd-rv32", "vcd-fir:8", "vcd-idle:8"]
# Analog and mixed transients (src/sim/runner.cpp, mixed_runner.cpp) of small models: what a point costs beside them. `tran-tol`: under
# `//! tolerance`, with steps of 1 ns at the most.
TRANSIENTS = ["tran-rc", "tran-ladder", "tran-mixed", "tran-tol"]
# What the event queue does (tests/bench/events/NAME.v), whatever the static schedule takes from it.
EVENTS = ["toggles", "gates_unit", "gates_mixed", "bus_bits", "tristate", "cells", "threads", "named", "nba_delay", "memory", "wide_net"]
WRONG = []   # designs whose program printed something else than --run


def transient(design, points):
    grid = lambda n: ", ".join("%dn" % k for k in range(n + 1))
    head = "//! solve\n//! print none\n%s//! time %s\n`include \"disciplines.vams\"\n`timescale 1ns/1ps\n"
    if design == "tran-tol":
        return head % ("//! tolerance maxstep=1n\n", "0, %dn" % points) + """module d();
  electrical a, b; ground g; electrical g;
  analog begin
    V(a, g) <+ sin(1.5707963e9 * $abstime);
    I(a, b) <+ V(a, b) / 1e3;
    I(b, g) <+ 1e-12 * ddt(V(b, g)) + 1e-14 * (limexp(V(b, g) / 0.02585) - 1.0);
    @(final_step) $strobe("%g", V(b));
  end
endmodule
"""
    sections = 1 if design != "tran-ladder" else 10
    nets = ["n%d" % k for k in range(sections + 1)]
    body = ["V(n0, g) <+ %s;" % ("s ? 1.0 : 0.0" if design == "tran-mixed" else "sin(1e8 * $abstime)")]
    for a, b in zip(nets, nets[1:]):
        body.append("I(%s, %s) <+ V(%s, %s) / 1e3;" % (a, b, a, b))
        body.append("I(%s, g) <+ 1e-11 * ddt(V(%s, g)) + 1e-14 * (limexp(V(%s, g) / 0.02585) - 1.0);" % (b, b, b))
    digital = "  reg s;\n  integer n;\n  initial begin s = 0; n = 0; forever #10 s = ~s; end\n  always @(posedge s) if (V(n1) > 0.2) n = n + 1;\n"
    return head % ("", grid(points)) + "module d();\n  electrical %s, g;\n  ground g;\n%s  analog begin\n    %s\n    @(final_step) $strobe(\"%%g\", V(%s));\n  end\nendmodule\n" % (
        ", ".join(nets), digital if design == "tran-mixed" else "", "\n    ".join(body), nets[-1])


def events(root, design, steps):
    with open(os.path.join(root, "tests", "bench", "events", design + ".v")) as f:
        return f"`define N {steps}\n" + f.read()


def changes(dump):
    """A value change dump but for its date, once."""
    if not os.path.exists(dump):
        return ""
    text = open(dump).read().split("$end", 1)[1]
    os.remove(dump)
    return text


def count(build, design, cycles, queue_alone=False):
    with tempfile.TemporaryDirectory() as tmp:
        return count_in(tmp, build, design, cycles, queue_alone)


def count_in(tmp, build, design, cycles, queue_alone):
    v, exe = os.path.join(tmp, "d.vams" if design in TRANSIENTS else "d.v"), os.path.join(tmp, "d")
    with open(v, "w") as f:
        if design in TRANSIENTS:
            f.write(transient(design, cycles))
            source = ["true"]
        elif queue_alone:
            f.write(events(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), design, cycles))
            source = ["true"]
        elif design in UNTUNED + OUTPUT or design.removeprefix("obs-").startswith(("rv32", "mix", "pli-")):
            source = [sys.executable, "-I", os.path.join(os.path.dirname(os.path.abspath(__file__)), "digital_rtl.py"), f"{design.removeprefix('pli-')}:{cycles}"]
        else:
            source = [build + "/vera-bench", "--source", f"dig-{design}:{cycles}"]
        subprocess.run(source, check=True, stdout=f)
    env = {k: x for k, x in os.environ.items() if not k.startswith("VERA_DIG_")}
    if queue_alone:
        env["VERA_DIG_PLAN"] = "0"
    access = ["--vpi-access=full"] if design.startswith("pli-") else []
    subprocess.run([build + "/vera", "-w", "--emit=exe", *access, "--target-cpu=x86-64-v3", "-o", exe, v], check=True, capture_output=True, env=env)
    r = subprocess.run(["valgrind", "--tool=callgrind", "--callgrind-out-file=/dev/null", exe], check=True, capture_output=True, text=True, env=env, cwd=tmp)
    dump = os.path.join(tmp, "dump.vcd")
    shown = r.stdout + changes(dump)
    if cycles > 10:   # the large designs beside the reference, once
        want = subprocess.run([build + "/vera", "-w", "--run", v], check=True, capture_output=True, text=True, env=env, cwd=tmp).stdout + changes(dump)
        if shown != want:
            print(f"  {design}: the program does not print what --run prints ({len(shown)} and {len(want)} characters)  WRONG")
            WRONG.append(design)
    return int(re.search(r"Collected : (\d+)", r.stderr).group(1))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True)
    ap.add_argument("--write-baseline", action="store_true")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count())
    a = ap.parse_args()
    a.build = os.path.abspath(a.build)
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
    # Counts, not times: they can be taken beside each other.
    now = {}
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        timed = [(d, pool.submit(count, a.build, d, 10), pool.submit(count, a.build, d, 2010)) for d in DESIGNS + UNTUNED + OUTPUT + TRANSIENTS]
        queued = [(d, pool.submit(count, a.build, d, 10, True), pool.submit(count, a.build, d, 60, True)) for d in EVENTS]
        for d, short, long in timed:
            now[f"start {d}"] = short.result()
            now[f"cycles {d}"] = long.result() - short.result()
        for d, short, long in queued:
            now[f"events {d}"] = long.result() - short.result()
    if WRONG:
        return 1
    if a.write_baseline:
        with open(path, "w") as f:
            f.write("# instructions of compiled programs, written by tools/digital_speed.py --write-baseline\n")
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
    # Half a per cent everywhere, which no single count shows.
    ratios = {k: math.log(n / old[k]) for k, n in now.items() if old.get(k)}
    if ratios:
        most = max(ratios, key=ratios.get)
        each = [f"{kind} {100 * math.expm1(statistics.fmean(r)):+.2f} %" for kind in ("start", "cycles", "events")
                if (r := [x for k, x in ratios.items() if k.startswith(kind)])]
        print(f"on average: {', '.join(each)}; the most: {most} {100 * math.expm1(ratios[most]):+.2f} %")
    print(f"digital speed: {len(now)} counts, {bad} worse")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
