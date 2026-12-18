#!/usr/bin/env python3
"""Compiled kernels against the reference interpreter, over the suite.

    tools/conformance/kernels.py --vamsc-test build/vamsc-test --suite <suite checkout>
                                 --tsv <run.py --tsv output> [--filter SUBSTR] [--jobs N]
                                 [--out kernels.tsv] [--stdlib DIR] [--timeout S]

For every fixture that run.py judged `pass` as a run fixture (the reference
interpreter runs it and its transcript is right), this runs

    vamsc-test --kernel-vs-machine --skip-systasks -x <lang> -I ... <fixture>

which builds every analog module of the fixture into a shared library and compares
its compiled kernels with the interpreter at a sequence of static and transient
points (tools/vamsc-test/main.cpp, kernelVsMachine): eval_point bit for bit,
eval_nodes through backward Euler and the elimination of its implicit unknowns.
System tasks are left out of the compiled code (--skip-systasks) unless --systasks
is given; with it, what every evaluation prints is compared too.

Each fixture ends up as one of
    same     every module's kernels agree with the interpreter
    gap      a module uses something the compiled kernels cannot do yet (named)
    diff     a value differs (the first difference is printed)
    none     no module with analog contributions
    error    the comparison could not be made (the library did not build, a crash)

Only the Python standard library is used; the suite is read, never written, and
nothing from it is executed except through vamsc.
"""
import argparse
import collections
import concurrent.futures
import csv
import os
import subprocess
import sys

XLANG = {"verilog-a": "verilog-a", "verilog-ams": "verilog-ams"}


def classify(status, out, err):
    first = (out.strip().splitlines() or [""])[0]
    if status == 0 and first.startswith("same"):
        return "same", first
    if status == 3 and first == "none":
        return "none", ""
    if first.startswith("gap "):
        return "gap", first[4:]
    if first.startswith("DIFF"):
        return "diff", " ".join(out.split())[:400]
    text = " ".join((out + " " + err).split())
    return "error", ("status %d: " % status) + text[:400]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--vamsc-test", required=True, help="build/vamsc-test")
    ap.add_argument("--suite", required=True, help="a checkout of the VAMS Conformance Suite")
    ap.add_argument("--tsv", required=True, help="run.py --tsv output: which fixtures the interpreter passes")
    ap.add_argument("--filter", default="", help="only fixtures whose path contains this")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1)
    ap.add_argument("--out", help="write one line per fixture here")
    ap.add_argument("--stdlib", help="directory holding disciplines.vams (default: <vamsc-test>/../stdlib)")
    ap.add_argument("--timeout", type=float, default=300.0)
    ap.add_argument("--systasks", action="store_true", help="compile the system tasks too and compare what they print")
    args = ap.parse_args()

    tool = os.path.abspath(args.vamsc_test)
    stdlib = os.path.abspath(args.stdlib or os.path.join(os.path.dirname(tool), "..", "stdlib"))
    tests_root = os.path.join(os.path.abspath(args.suite), "tests")
    include = os.path.join(tests_root, "include")
    fixtures = []
    with open(args.tsv, newline="") as f:
        for row in csv.DictReader(f, delimiter="\t"):
            if row["verdict"] == "pass" and row["expected"] == "run" and row["language"] in XLANG and args.filter in row["path"]:
                fixtures.append((row["path"], row["language"]))

    def one(item):
        path, lang = item
        full = os.path.join(tests_root, path)
        argv = [tool, "--kernel-vs-machine"] + ([] if args.systasks else ["--skip-systasks"]) + ["-x", XLANG[lang], "-I", include, "-I", os.path.dirname(full), "-I", stdlib, full]
        try:
            p = subprocess.run(argv, capture_output=True, text=True, timeout=args.timeout, stdin=subprocess.DEVNULL)
            return path, classify(p.returncode, p.stdout, p.stderr)
        except subprocess.TimeoutExpired:
            return path, ("error", "timeout")

    results = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        for path, verdict in pool.map(one, fixtures):
            results[path] = verdict
    counts = collections.Counter(v[0] for v in results.values())
    gaps = collections.Counter(v[1].split(": ", 1)[-1] for v in results.values() if v[0] == "gap")
    if args.out:
        with open(args.out, "w") as f:
            f.write("path\tresult\tdetail\n")
            for path in sorted(results):
                f.write("%s\t%s\t%s\n" % (path, results[path][0], results[path][1].replace("\t", " ")))
    print("%d fixtures the interpreter passes as run fixtures" % len(results))
    for kind in ("same", "gap", "diff", "none", "error"):
        print("  %-5s %d" % (kind, counts[kind]))
    if gaps:
        print("gaps (what the compiled kernels cannot do yet):")
        for what, n in gaps.most_common():
            print("  %4d  %s" % (n, what))
    for kind in ("diff", "error"):
        for path in sorted(p for p, v in results.items() if v[0] == kind):
            print("%s %s: %s" % (kind, path, results[path][1]))
    return 1 if counts["diff"] else 0


if __name__ == "__main__":
    sys.exit(main())
