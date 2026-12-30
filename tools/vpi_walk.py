#!/usr/bin/env python3
"""Walks over the sources of tests/run and tests/mixed with a VPI application that asks every object for everything
(tools/vpi_walk.c). Bad: a crash, a finding of a sanitizer, a walk that does not end.

  python3 tools/vpi_walk.py --vamsc build/vamsc [--filter part of a path] [--seconds 60] [--every 1]
"""
import argparse, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WALK = re.compile(r"vpi_walk: (?:before|at 1|after): (\d+) objects.* (\d+) questions")
FINDING = re.compile(r"ERROR: AddressSanitizer|runtime error:|LeakSanitizer|internal compiler error|Assertion")

def cli():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--vamsc", required=True)
    a.add_argument("--filter", default="")
    a.add_argument("--seconds", type=int, default=60, help="for one source")
    a.add_argument("--every", type=int, default=1, help="every n-th source only")
    a.add_argument("sources", nargs="*", help="instead of tests/run and tests/mixed")
    o = a.parse_args()
    vamsc = os.path.abspath(o.vamsc)
    sources = [os.path.abspath(s) for s in o.sources] or sorted(
        os.path.join(ROOT, "tests", part, f) for part in ("run", "mixed") for f in os.listdir(os.path.join(ROOT, "tests", part))
        if f.endswith((".v", ".va", ".vams")))
    sources = [s for s in sources if o.filter in s][::o.every]
    walked = objects = questions = bad = 0
    with tempfile.TemporaryDirectory(prefix="vamsc-walk-") as where:
        app = os.path.join(where, "walk.so")
        subprocess.run([os.environ.get("CC", "cc"), "-O1", "-shared", "-fPIC", "-I", os.path.join(ROOT, "include/vams/vpi"),
                        os.path.join(ROOT, "tools/vpi_walk.c"), "-o", app], check=True)
        for source in sources:
            with open(source, errors="replace") as f:
                first = re.match(r"//@ args: (.*)", f.readline())
            args = first.group(1).split() if first else []
            if any(x.startswith(("--vpi", "--emit", "--dump")) for x in args):
                continue
            command = [vamsc, "-w", "--color=never", *[x for x in args if x != "--run"], "--run", f"--vpi={app}", source]
            why = ""
            try:
                r = subprocess.run(command, cwd=where, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=o.seconds)
                text = r.stdout.decode(errors="replace")
                if r.returncode not in (0, 1, 2, 3, 77):  # (77: a directive the runner does not have)
                    why = f"exit status {r.returncode}"
                elif m := FINDING.search(text):
                    why = m.group(0)
            except subprocess.TimeoutExpired as e:
                text, why = (e.stdout or b"").decode(errors="replace"), f"not done after {o.seconds} s"
            walks = WALK.findall(text)
            walked += bool(walks)
            objects += sum(int(n) for n, _ in walks)
            questions += sum(int(n) for _, n in walks)
            if why:
                bad += 1
                at = FINDING.search(text)
                shown = text[at.start():] if at else text[-1500:]
                print(f"FAIL {os.path.relpath(source, ROOT)}: {why}\n     " + "\n     ".join(l[:200] for l in shown.splitlines()[:14]), flush=True)
    print(f"vpi_walk: {len(sources)} sources, {walked} walked, {objects} objects, {questions} questions, {bad} bad")
    return 1 if bad else 0

if __name__ == "__main__":
    sys.exit(cli())
