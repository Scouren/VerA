#!/usr/bin/env python3
"""Damaged copies of the sources of tests/ through the compiler: whatever it says, it must not crash
or find an error of its own.

  python3 tools/mutate.py --vamsc build-sanitize/vamsc --seeds 100..139 [--keep DIR]

One seed is one source, one way to damage it and one use of the compiler, always the same.
"""
import argparse, os, random, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUITES = ("run", "mixed", "hier", "lrm", "rtlil", "sema", "backend", "parser", "preproc")
USES = [["--run"], ["--run"], ["--emit=rtlil", "-o", "x.il"], ["--emit=shared", "-O0", "-o", "x.so"], ["--dump=ast"], ["--emit=exe", "-O0", "-o", "x"]]
PIECES = [b"99999999999999999999", b"-1", b"1e400", b"2147483648", b"4294967296", b"(((((", b")))", b"\0", b'"', b"{", b"}", b"[-1]", b"'bx", b"/*", b"`"]
NUMBERS = [b"0", b"-1", b"65536", b"2147483647", b"4294967295", b"18446744073709551616", b"1000000"]
BAD = re.compile(rb"runtime error|Sanitizer|internal (compiler )?error|Assertion")

def damage(source, r):
    b = bytearray(source)
    for _ in range(r.choice([1, 1, 2, 4])):
        if not b:
            break
        kind, i = r.randrange(8), r.randrange(len(b))
        j = min(len(b), i + r.choice([1, 2, 8, 40]))
        if kind == 0:
            del b[i:j]
        elif kind == 1:
            b[i:i] = b[i:j] * r.choice([1, 2, 50])
        elif kind == 2:
            b[i] = r.randrange(256)
        elif kind == 3:
            b[i:i] = r.choice(PIECES)
        elif kind == 4:
            del b[i:]
        elif kind == 5:
            at = r.randrange(len(b))
            b[i:i] = b[at:at + 20]
        elif kind == 6:
            b[i:j] = bytes(r.choice(b"()[]{};:,.*+-=<>") for _ in range(j - i))
        elif numbers := list(re.finditer(rb"\d+", bytes(b))):
            n = r.choice(numbers)
            b[n.start():n.end()] = r.choice(NUMBERS)
    return bytes(b)

def cli():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("--vamsc", required=True)
    a.add_argument("--seeds", default="1..40")
    a.add_argument("--keep", help="a directory for the sources that fail")
    a.add_argument("-j", type=int, default=1)
    a.add_argument("--seconds", type=int, default=120)
    o = a.parse_args()
    vamsc = os.path.abspath(o.vamsc)
    first, _, last = o.seeds.partition("..")
    sources = sorted(os.path.join(at, f) for s in SUITES for at, _, files in os.walk(os.path.join(ROOT, "tests", s)) for f in files
                     if f.endswith((".v", ".va", ".vams")) and os.path.getsize(os.path.join(at, f)) < 20000)
    os.environ["ASAN_OPTIONS"] = os.environ.get("ASAN_OPTIONS", "") + ":hard_rss_limit_mb=2400"

    def one(seed):
        r = random.Random(seed)
        path = r.choice(sources)
        with open(path, "rb") as f:
            text = damage(f.read(), r)
        use = r.choice(USES)
        # Nothing outside the scratch directory: a damaged file name could be any.
        if b'"/' in text or b".." in text:
            return None
        ext = os.path.splitext(path)[1]
        with tempfile.TemporaryDirectory(prefix="vamsc-mutate-") as where:
            with open(os.path.join(where, "m" + ext), "wb") as f:
                f.write(text)
            try:
                p = subprocess.run([vamsc, "-w", "--no-cache", *use, "m" + ext], cwd=where, stdin=subprocess.DEVNULL, capture_output=True, timeout=o.seconds)
                said = p.stdout + p.stderr
                hit = BAD.search(said)
                if p.returncode >= 0 and p.returncode <= 3 and not hit:
                    return None
                line = next((l for l in said.decode(errors="replace").splitlines() if BAD.search(l.encode())), "")
                why = f"status {p.returncode} {line[:200]}"
            except subprocess.TimeoutExpired:
                why = f"no end within {o.seconds} s"
        if o.keep:
            os.makedirs(o.keep, exist_ok=True)
            with open(os.path.join(o.keep, f"{seed}{ext}"), "wb") as f:
                f.write(text)
        return f"seed {seed}: {os.path.relpath(path, ROOT)} {' '.join(use)}: {why}"

    seeds = range(int(first), int(last or first) + 1)
    with ThreadPoolExecutor(o.j) as pool:
        found = [x for x in pool.map(one, seeds) if x]
    print("\n".join(found + [f"damaged sources: {len(seeds)} seeds, {len(found)} bad"]))
    return 1 if found else 0

if __name__ == "__main__":
    sys.exit(cli())
