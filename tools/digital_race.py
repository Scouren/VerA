#!/usr/bin/env python3
"""Compiled digital programs against Verilator, the same checksum required of both.

    tools/digital_race.py --vamsc build/vamsc --verilator PATH [--set untuned|tuned|tests|blocks|benches] [--bench build/vamsc-bench]
                          [--dir DIR] [--target SECONDS] [--json FILE [--before FILE]] [DESIGN...]

DESIGN: what tools/digital_rtl.py takes, without the number of cycles (rv32, mix:1:250, obs-ooo:16, drv-, rnd-, dsp-, log-, vcd-, gate-,
tb-rv32, ...); with --bench, what `vamsc-bench --source` takes (dig-cpu:128, dig-obs-cpu:1); file:PATH, a source with a module
`bench`; test:NAME, one of Verilator's own regression tests, read where Verilator is (--verilator) and copied to --dir only. --set names many; blocks and benches are the sources of
tests/bench/blocks: modules as engineers write them, and whole benches (they have a `module top`). Those, and a source with a delay in it, run
against `verilator --binary --timing`. What Verilator does not take is listed without a ratio.

Verilator's program is built with g++ and with clang++ (--cxx), and the faster one counts. Its clock is a loop in C++, the
fastest it has. The speed is the difference of a long and a short run (user + system seconds, the best of --rounds, ours first and then theirs first; wall time
with --threads above 1), so that start-up does not count; --lock FILE is held meanwhile. Checksums are compared after 0, 1, 7, 200
and 3000 cycles and at the length of the shorter long run; a digit that is x or z in ours (Verilator has two states) equals any.

The table has the worst first. The exit status is 1 when a checksum differs, a program could not be made, a design never entered its
kernels, or some of its `always` blocks and assignments run beside them, by events (`beside`), 5 to 500 times slower: the constructs that do
that are the ones to lift (VAMSC_DIG_STATS=3 when compiling names them).
"""
import argparse
import hashlib
import fcntl
import importlib.util
import json
import os
import re
import resource
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("digital_rtl", os.path.join(HERE, "digital_rtl.py"))
rtl = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
sys.modules["digital_rtl"] = rtl
spec.loader.exec_module(rtl)

DRIVER = """#include "Vbench.h"
#include "verilated.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
// $random(seed), as IEEE 1364-2005 17.9.3 gives it
__attribute__((optimize("fp-contract=off"))) static int32_t vrandom(int32_t& seed) {
  if (seed == 0) seed = 259341593;
  const uint32_t s = 69069u * static_cast<uint32_t>(seed) + 1u, bits = (s >> 9) | 0x3f800000u;
  seed = static_cast<int32_t>(s);
  float f;
  std::memcpy(&f, &bits, 4);
  double c = f;
  c += c * 0.00000011920928955078125;
  c = 4294967295.0 * (c - 1.0) - 2147483648.0;
  c = (c + 2147483648.0) / 4294967295.0 * 4294967296.0 - 2147483648.0;
  return static_cast<int32_t>(static_cast<int64_t>(c >= 0 ? c : c - 1));
}
int main(int, char** argv) {
  const long cycles = std::atol(argv[1]);
  VerilatedContext ctx;
  ctx.threads(%(threads)d);
  Vbench d{&ctx};
  uint32_t sum = 0, en = 1;
  int32_t seed = 1;
  auto cycle = [&] { d.clk = en; d.eval(); d.clk = 0; d.eval(); };
  auto next = [&] { d.sel = (((d.sel << 1) | (d.sel >> 31)) + 0x9e3779b9u) & ~2u; };
  auto look = [&] { sum = ((sum << 1) | (sum >> 31)) ^ d.q; };
  (void)seed; (void)next; (void)look;
  d.clk = 0; d.rst = 1; d.sel = 0; d.eval();
  for (int i = 0; i < 4; ++i) cycle();
  d.eval(); d.rst = 0; d.eval();
  for (long i = 0; i < cycles; ++i) { %(loop)s }
  for (uint32_t k = 0; k < %(words)d; ++k) { d.sel = k; d.eval(); look(); }
  std::printf("%%08x\\n", sum);
  d.final();
}
"""
LOOPS = {
    "": "cycle();",
    "obs": "cycle(); look();",
    "drv": "next(); cycle(); look();",
    "rnd": "d.sel = vrandom(seed) & ~2u; cycle(); look();",
    "dsp": 'cycle(); look(); if (i % 1000 == 999) std::printf("sum %08x\\n", sum);',
    "log": 'cycle(); look(); std::printf("%11ld %08x ", i, sum); for (int b = 7; b >= 0; --b) std::putchar("01"[d.q >> b & 1]); std::putchar(\'\\n\');',
    "gate": "next(); en = (d.sel >> 3 | d.sel >> 7) & 1; cycle(); look();",
    "tb": "d.clk = 1; d.eval(); next(); d.clk = 0; d.eval(); look();",
}


SETS = {
    "tuned": "obs-rv32 obs-crypto obs-mix:1:60".split(),
    "untuned": """obs-tri:32 obs-xbar:16:64 obs-tri:8 obs-noc:4 obs-func:4 obs-func:32 obs-ooo:16 obs-ooo:64 obs-latch:64 obs-latch:16 obs-xr:128
        obs-wallace:16 obs-wallace:40 obs-fir:64:4 obs-xr:16 obs-rv32:2 obs-rv32:4 obs-busy:512 obs-rom:256 obs-chain:1000 obs-chain:100 obs-idle:256
        obs-idle:64 obs-fir:16 obs-mix:2:60 obs-mix:3:120 obs-busy:64 obs-crypto:3 obs-wide:4096 obs-wide:512 obs-rv32 obs-crypto obs-mem:20
        obs-mem:12 obs-chk:16 obs-chk:16:7 log-fir:16 log-chk:16:1""".split(),
    "vcd": "vcd-rv32 vcd-fir:16 vcd-idle:64".split(),
    "tests": """case_deep case_dupitems case_onehot case_reducer func_endian func_noinl func_outfirst func_plog func_sum gate_implicit gen_assign
        gen_for_shuffle gen_forif if_deep inst_array_partial inst_mnpipe inst_notunsized math_clog2 math_concat0 math_cond_huge math_imm math_pow2
        math_precedence math_shift_rep math_swap math_vliw mem_file mem_func mem_iforder mod_recurse opt_table_fsm param_sel select_ascending
        select_lhs_oob2 select_little select_negative tri_array_bufif tri_eqcase unopt_combo""".split(),
}

BLOCKS = os.path.join(os.path.dirname(HERE), "tests", "bench", "blocks")
for name in sorted(os.listdir(BLOCKS)):
    if name.endswith(".v"):
        bench = "module top;" in open(os.path.join(BLOCKS, name)).read()
        SETS.setdefault("benches" if bench else "blocks", []).append("file:" + os.path.join(BLOCKS, name))


def verilator_test(root, name):
    """Module t of test_regress/t/t_NAME.v as a design without an end: its state `sum` is the output."""
    text = open(os.path.join(root, "test_regress", "t", f"t_{name}.v"), errors="replace").read()
    text = re.sub(r"\$(finish|stop)(\(\d\))?\s*;", ";", text)
    text = re.sub(r"`checkh?d?\([^;]*\);", ";", text)
    wide = int(re.search(r"reg\s*\[(\d+):0\]\s*sum\s*;", text).group(1)) >= 63
    q = "t.sum[31:0]" + (" ^ t.sum[63:32]" if wide else "")
    return text + f"\nmodule bench(input clk, input rst, input [31:0] sel, output [31:0] q);\n  t t(.clk(clk));\n  assign q = {q};\nendmodule\n"


def run(cmd, env=None, cwd=None, out=subprocess.PIPE, limit=900):
    r0, t0 = resource.getrusage(resource.RUSAGE_CHILDREN), time.perf_counter()
    p = subprocess.run(cmd, stdout=out, stderr=subprocess.PIPE, text=True, env=env, cwd=cwd, timeout=limit)
    t1, r1 = time.perf_counter(), resource.getrusage(resource.RUSAGE_CHILDREN)
    if p.returncode:
        raise RuntimeError(f"{os.path.basename(cmd[0])}: status {p.returncode}: {(p.stderr or p.stdout or '')[-600:]}")
    return p, t1 - t0, r1.ru_utime + r1.ru_stime - r0.ru_utime - r0.ru_stime


def checksum(out):
    """The last line of eight digits, and all the text before it, in short (in any order: which process of a time step prints first is open)."""
    lines = [" ".join(x.split()).lower() for x in out.splitlines() if not x.startswith(("- ", "$finish"))]
    at = [i for i, s in enumerate(lines) if len(s) == 8 and all(c in "0123456789abcdefxz" for c in s)]
    if not at:
        return None, ""
    return lines[at[-1]], hashlib.sha1("\n".join(sorted(lines[: at[-1]])).encode()).hexdigest()[:8]


def same(ours, theirs, text):
    """2: equal; 1: but for unknown digits; 0: different."""
    if ours[0] is None or theirs[0] is None:
        return 0
    if ours[0] == theirs[0]:
        return 2 if not text or ours[1] == theirs[1] else 0
    return int(all(x in "xz" or x == y for x, y in zip(ours[0], theirs[0])))


class Tool:
    """One program for all lengths (`+n=`), but for the designs of vamsc-bench."""

    def __init__(self, a, design, cxx=None):
        self.a, self.design, self.cxx, self.exes, self.build, self.size, self.notes = a, design, cxx, {}, 0.0, 0, ""
        self.name = f"verilator, {cxx}" if cxx else "vamsc"
        self.style = "obs" if design.startswith(("dig-obs-", "file:", "test:")) else rtl.split_style(design)[0]
        if design.startswith("file:") and re.search(r"module top;|#\s*[\w(]", re.sub(r"//.*|#\s*\(\s*(?=\.|parameter)|\w+\s*#\s*\(", "", open(design[5:]).read())):
            self.style = "timed"

    def text(self, cycles):
        """The design, the bench, and how many words of output it has."""
        kind, _, rest = self.design.partition(":")
        if self.design.startswith("dig-"):
            text = subprocess.run([self.a.bench, "--source", f"{self.design}:{cycles}"], capture_output=True, text=True, check=True).stdout
            words = int(self.design.split(":")[1])
        elif kind in ("file", "test"):
            words = 1
            text = open(rest).read() if kind == "file" else verilator_test(self.a.root, rest)
            if "module top;" not in text:
                text += rtl.bench("obs", "n", words, True)
        else:
            text, words = rtl.source(self.design + ":n")
        at = text.index("module top;")
        return text[:at], text[at:], words

    def exe(self, cycles):
        key = cycles if not self.cxx and self.design.startswith("dig-") else 0
        if key in self.exes:
            return self.exes[key]
        text, bench, words = self.text(cycles)
        env = {k: v for k, v in os.environ.items()}
        if self.cxx:
            env.pop("LD_LIBRARY_PATH", None)
            env["VERILATOR_ROOT"] = self.a.root
            main = DRIVER % {"threads": self.a.threads, "loop": LOOPS.get(self.style, ""), "words": 0 if self.style == "tb" else words}
            vcd = self.style in ("vcd", "timed")
            tag = hashlib.sha1((text + (bench if vcd else main) + self.cxx).encode()).hexdigest()[:12]
        else:
            tag = f"ours-{os.getpid()}"
        d = os.path.join(self.a.dir, f"{self.design.replace(':', '-').replace('/', '_')[-60:]}-{key}-t{self.a.threads}-{tag}")
        exe = os.path.join(d, "prog")
        if not self.cxx or not os.path.exists(exe) or not os.path.exists(d + "/seconds"):
            os.makedirs(d, exist_ok=True)
            if self.design.startswith("file:"):   # what it reads
                for x in os.listdir(os.path.dirname(self.design[5:]) or "."):
                    if x.endswith(".hex"):
                        shutil.copy(os.path.join(os.path.dirname(self.design[5:]), x), d)
            with open(d + "/d.v", "w") as f:
                f.write(text + (bench if not self.cxx or vcd else ""))
            if self.cxx:
                cmd = [self.a.verilator, "-O3", "--x-assign", "fast", "--x-initial", "fast", "--no-assert", "-Wno-fatal", "-Wno-lint", "-Wno-style", "-CFLAGS", "-march=native",
                       "-MAKEFLAGS", f"OPT_FAST=-O3 OPT_SLOW=-O0 CXX={self.cxx} LINK={self.cxx}", "-j", "1", "--threads", str(self.a.threads), "--Mdir", d + "/obj", "-o", exe]
                if vcd:
                    cmd += ["--binary", "--timing"] + ["--trace-vcd"] * (self.style == "vcd") + (["-CFLAGS", "-std=c++20"] if "clang" in self.cxx else []) + ["--top-module", "top", d + "/d.v"]
                else:
                    with open(d + "/main.cpp", "w") as f:
                        f.write(main)
                    cmd += ["--cc", "--exe", "--build", "--top-module", "bench", d + "/d.v", d + "/main.cpp"]
                seconds = run(cmd, env)[2]
                shutil.rmtree(d + "/obj", ignore_errors=True)
                with open(d + "/seconds", "w") as f:
                    f.write(str(seconds))
            else:
                p, _, self.build = run([self.a.vamsc, "-w", "-O3", "--no-cache", "--emit=exe", "-o", exe, d + "/d.v"], dict(env, VAMSC_DIG_STATS="1"))
                self.notes = p.stderr
        if self.cxx:
            self.build = float(open(d + "/seconds").read())
        self.size = os.path.getsize(exe)
        self.exes[key] = exe
        return exe

    def run(self, cycles, quiet=False, stats=False):
        env = {k: v for k, v in os.environ.items() if k != "LD_LIBRARY_PATH"}
        if self.a.threads > 1:
            env["VAMSC_DIG_THREADS"] = str(self.a.threads)
        if stats:
            env["VAMSC_DIG_STATS"] = "1"
        exe = self.exe(cycles)
        arg = [] if self.design.startswith("dig-") and not self.cxx else [f"+n={cycles}"] if not self.cxx or self.style in ("vcd", "timed") else [str(cycles)]
        if quiet:
            with open(os.devnull, "w") as null:
                p, wall, cpu = run([exe] + arg, env, os.path.dirname(exe), null)
        else:
            p, wall, cpu = run([exe] + arg, env, os.path.dirname(exe))
        return p, wall if self.a.threads > 1 else cpu

    def time(self):
        """Nanoseconds of a cycle, and the length of the long run."""
        c = 2000
        start = self.run(1, True)[1]   # (a large memory takes a while to fill)
        took = self.run(c, True)[1] - start
        while took < self.a.target * 0.5 and c < 2_000_000_000:
            c = int(c * min(50, max(2, self.a.target / max(took, 1e-3))))
            took = self.run(c, True)[1] - start
        short = max(c // 10, 1)
        best = dict.fromkeys((c, short), 1e9)
        for _ in range(4):   # (a loaded machine: the short run cannot take most of the long one)
            best = {x: min(best[x], *(self.run(x, True)[1] for _ in range(self.a.rounds))) for x in best}
            if best[c] > 2 * best[short]:
                break
        return max(best[c] - best[short], best[c] / 10) / (c - short) * 1e9, c


def race(a, design):
    r = {"design": design}
    ours = Tool(a, design)
    others = []
    for cxx in a.cxx if a.verilator else []:
        t = Tool(a, design, cxx)
        try:
            t.exe(0)
            others.append(t)
        except RuntimeError as e:   # one of the two compilers is enough; none: there is no ratio
            r.setdefault("no_program", {})[cxx] = str(e)[-200:]
    text = ours.style in ("log", "dsp")
    ours.exe(200)
    r["compile"], r["size"], r["kernel"] = round(ours.build, 2), ours.size, " ".join(x for x in ours.notes.splitlines() if x.startswith("vamsc digital components"))[25:]
    m = re.search(r"entered (\d+) times, (\d+) cycles one by one \((\d+) stopped", ours.run(3000, stats=True)[0].stderr)
    r["entered"], r["stopped"] = (int(m.group(1)), int(m.group(3))) if m else (0, 0)
    b = re.search(r"beside: (\d+) of \d+ processes, (\d+) of", r["kernel"])
    r["beside"] = int(b.group(1)) + int(b.group(2)) if b else 0
    alike, unknown = 2, False
    for n in (0, 1, 7, 200, 3000):
        mine = checksum(ours.run(n)[0].stdout)
        for t in others[:1]:
            theirs = checksum(t.run(n)[0].stdout)
            level = same(mine, theirs, text)
            alike, unknown = min(alike, level), unknown or any(c in "xz" for c in mine[0] or "")
            if not level:
                r.setdefault("differs", []).append((n, mine[0], theirs[0]))
    lock = open(a.lock, "w") if a.lock else None
    if lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
    r["load"] = round(os.getloadavg()[0], 1)
    most, best = 1 << 40, {}
    for t in [ours, *others, *others[::-1], ours]:   # in both orders
        ns, c = t.time()
        most, best[t.name] = min(most, c), min(ns, best.get(t.name, ns))
    r["ns"] = best[ours.name]
    for t in others:
        r.setdefault("theirs", {})[t.cxx] = round(best[t.name], 2)
        r.setdefault("their_compile", {})[t.cxx] = round(t.build, 1)
    if lock:
        lock.close()
    for t in others[:1]:
        mine, theirs = checksum(ours.run(most)[0].stdout), checksum(t.run(most)[0].stdout)
        level = same(mine, theirs, text)
        alike = min(alike, level)
        if not level:
            r.setdefault("differs", []).append((most, mine[0], theirs[0]))
    if not alike and unknown and all(w[1] for w in r["differs"]):   # an x came to a branch: Verilator, with two states, went on with a value
        alike = 1
    r["ns"], r["same"] = round(r["ns"], 2), alike
    if others:
        r["ratio"] = round(min(r["theirs"].values()) / max(r["ns"], 0.01), 4)
    return r


def show(rows, before):
    old = {r["design"]: r for r in before}
    print(f"{'design':22} {'ratio':>7}{'  before' if before else ''} {'ours ns':>9} {'theirs ns':>22} {'compile s':>12} {'entered':>7} {'beside':>6}  checksum")
    for r in sorted(rows, key=lambda r: r.get("ratio", 0)):
        if "error" in r:
            print(f"{r['design'].replace('file:' + BLOCKS + '/', ''):22} FAILED  {r['error'][-300:]!r}")
            continue
        was = f"{old[r['design']].get('ratio', 0):8.3f}" if r["design"] in old else " " * 8
        theirs = " / ".join(f"{v:.0f}" for v in r.get("theirs", {}).values())
        print(f"{r['design'].replace('file:' + BLOCKS + '/', ''):22} {r.get('ratio', 0):7.3f}{was if before else ''} {r['ns']:9.1f} {theirs:>22} {r['compile']:6.1f} /{max(r.get('their_compile', {'': 0}).values()):4.0f} {r['entered']:7} {r.get('beside', 0):6}  " +
              ("DIFFERS " + str(r["differs"][:2]) if not r["same"] else "x, and digits differ behind it" if r.get("differs") else "x" if r["same"] == 1 else "same"))
    n = [r["ratio"] for r in rows if "ratio" in r]
    if n:
        mean = 1.0
        for x in n:
            mean *= max(x, 1e-6) ** (1 / len(n))
        print(f"{len(n)} designs: lost {sum(x < 1 for x in n)}, by more than 10x {sum(x < 0.1 for x in n)}, geometric mean {mean:.2f}; entered 0 times: {sum(not r.get('entered') for r in rows)}, partly beside: {sum(bool(r.get('beside')) for r in rows)}")


def main():
    ap = argparse.ArgumentParser(formatter_class=argparse.RawDescriptionHelpFormatter, description=__doc__)
    ap.add_argument("--vamsc", required=True)
    ap.add_argument("--verilator")
    ap.add_argument("--cxx", default="g++,clang++", help="the compilers of Verilator's program")
    ap.add_argument("--bench")
    ap.add_argument("--set", action="append", default=[], choices=sorted(SETS))
    ap.add_argument("--threads", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--target", type=float, default=1.0)
    ap.add_argument("--dir", default="/tmp/digital-race")
    ap.add_argument("--lock", help="a file to hold while programs are timed")
    ap.add_argument("--json", help="the results are kept here, one design to a line; those that it has are not run again")
    ap.add_argument("--before", help="such a file, to compare with")
    ap.add_argument("designs", nargs="*")
    a = ap.parse_args()
    a.cxx = [c for c in a.cxx.split(",") if shutil.which(c)]
    a.vamsc = os.path.abspath(a.vamsc)
    if a.verilator:
        a.verilator = os.path.abspath(a.verilator)
        a.root = os.path.dirname(os.path.dirname(a.verilator))
    designs = a.designs + [("test:" if s == "tests" else "") + d for s in a.set for d in SETS[s]]
    rows, done = [], {}
    if a.json and os.path.exists(a.json):
        done = {r["design"]: r for r in map(json.loads, open(a.json))}
    for d in designs:
        r = done.get(d)
        if not r:
            try:
                r = race(a, d)
            except (RuntimeError, subprocess.TimeoutExpired, OSError) as e:
                r = {"design": d, "error": str(e)}
            print(json.dumps(r), file=sys.stderr, flush=True)
            if a.json and "error" not in r:
                with open(a.json, "a") as f:
                    f.write(json.dumps(r) + "\n")
        rows.append(r)
    show(rows, list(map(json.loads, open(a.before))) if a.before else [])
    return int(any("error" in r or not r["same"] or not r["entered"] or r.get("beside") for r in rows))


if __name__ == "__main__":
    sys.exit(main())
