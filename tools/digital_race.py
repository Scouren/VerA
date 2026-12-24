#!/usr/bin/env python3
"""Compiled digital programs against Verilator, the same checksum required of both.

    tools/digital_race.py --vamsc build/vamsc --verilator PATH [--bench build/vamsc-bench] [--threads N]
                          [--dir DIR] [--target SECONDS] DESIGN...

DESIGN: what tools/digital_rtl.py takes (rv32:1000, mix:1:250:1000, obs-rv32:1000, drv-, rnd-, dsp-, gate-, tb-rv32:1000, ...) or, with
--bench, what `vamsc-bench --source` takes (dig-cpu:128:1000, dig-obs-cpu:1:1000). The last number is
where checksums are compared first; the runs that are timed are as long as --target asks for,
and compared too. The speed is the difference of a long and a short run (user + system seconds, the
best of --rounds; wall time with --threads above 1), so that start-up does not count. Verilator's
clock is a loop in C++, the fastest it has; its programs are kept in --dir and not built twice.
"""
import argparse
import hashlib
import importlib.util
import os
import resource
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("digital_rtl", os.path.join(HERE, "digital_rtl.py"))
rtl = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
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
  d.rst = 0;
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
    "gate": "next(); en = (d.sel >> 3 | d.sel >> 7) & 1; cycle(); look();",
    "tb": "d.clk = 1; d.eval(); next(); d.clk = 0; d.eval(); look();",
}


def run(cmd, env=None):
    r0, t0 = resource.getrusage(resource.RUSAGE_CHILDREN), time.perf_counter()
    p = subprocess.run(cmd, capture_output=True, text=True, env=env)
    t1, r1 = time.perf_counter(), resource.getrusage(resource.RUSAGE_CHILDREN)
    if p.returncode:
        raise RuntimeError(f"{os.path.basename(cmd[0])}: status {p.returncode}: {(p.stderr or p.stdout)[-600:]}")
    return p.stdout, t1 - t0, r1.ru_utime + r1.ru_stime - r0.ru_utime - r0.ru_stime


def checksum(out):
    """The last line of eight hexadecimal digits, and all the text before it, in short."""
    lines = [x.strip().lower() for x in out.splitlines()]
    at = [i for i, s in enumerate(lines) if len(s) == 8 and all(c in "0123456789abcdef" for c in s)]
    if not at:
        return None
    before = "\n".join(lines[: at[-1]])
    return lines[at[-1]] + ("+" + hashlib.sha1(before.encode()).hexdigest()[:8] if before else "")


class Tool:
    def __init__(self, a, name, design):
        self.a, self.name, self.design, self.exes, self.build = a, name, design, {}, 0.0

    def text(self, cycles):
        d = f"{self.design}:{cycles}"
        if d.startswith("dig-"):
            text = subprocess.run([self.a.bench, "--source", d], capture_output=True, text=True, check=True).stdout
            return text, int(self.design.split(":")[1])
        return rtl.source(d)

    def exe(self, cycles):
        key = 0 if self.name == "verilator" else cycles
        if key in self.exes:
            return self.exes[key]
        text, words = self.text(cycles)
        env = dict(os.environ)
        if self.name == "verilator":
            text = text[: text.index("module top;")]   # the bench is DRIVER
            env.pop("LD_LIBRARY_PATH", None)
            env["VERILATOR_ROOT"] = os.path.dirname(os.path.dirname(os.path.abspath(self.a.verilator)))
            style = "obs" if self.design.startswith("dig-obs-") else rtl.split_style(self.design)[0]
            main = DRIVER % {"threads": self.a.threads, "loop": LOOPS[style], "words": 0 if style == "tb" else words}
            tag = hashlib.sha1((text + main).encode()).hexdigest()[:12]
        else:
            tag = "ours"
        d = os.path.join(self.a.dir, f"{self.name}-{self.design.replace(':', '-')}-{key}-t{self.a.threads}-{tag}")
        exe = os.path.join(d, "prog")
        if self.name != "verilator" or not os.path.exists(exe):
            os.makedirs(d, exist_ok=True)
            with open(d + "/d.v", "w") as f:
                f.write(text)
            if self.name == "verilator":
                with open(d + "/main.cpp", "w") as f:
                    f.write(main)
                cmd = [self.a.verilator, "--cc", "--exe", "--build", "--top-module", "bench", "-O3", "--x-assign", "fast", "--x-initial", "fast", "--no-assert",
                       "-Wno-fatal", "-Wno-lint", "-Wno-style", "-CFLAGS", "-march=native", "-MAKEFLAGS", "OPT_FAST=-O3 OPT_SLOW=-O0", "-j", "1",
                       "--threads", str(self.a.threads), "--Mdir", d + "/obj", "-o", exe, d + "/d.v", d + "/main.cpp"]
            else:
                cmd = [self.a.vamsc, "-w", "-O3", "--emit=exe", "-o", exe, d + "/d.v"]
            self.build = run(cmd, env)[2]
        self.exes[key] = exe
        return exe

    def run(self, cycles):
        env = {k: v for k, v in os.environ.items() if k != "LD_LIBRARY_PATH"}
        if self.a.threads > 1:
            env["VAMSC_DIG_THREADS"] = str(self.a.threads)
        out, wall, cpu = run([self.exe(cycles)] + ([str(cycles)] if self.name == "verilator" else []), env)
        return checksum(out), wall if self.a.threads > 1 else cpu


def main():
    ap = argparse.ArgumentParser(formatter_class=argparse.RawDescriptionHelpFormatter, description=__doc__)
    ap.add_argument("--vamsc", required=True)
    ap.add_argument("--verilator")
    ap.add_argument("--bench")
    ap.add_argument("--threads", type=int, default=1)
    ap.add_argument("--rounds", type=int, default=3)
    ap.add_argument("--target", type=float, default=1.0)
    ap.add_argument("--dir", default="/tmp/digital-race")
    ap.add_argument("designs", nargs="+")
    a = ap.parse_args()
    bad = 0
    for d in a.designs:
        design, first = d.rsplit(":", 1)
        tools = [Tool(a, n, design) for n in (["verilator"] if a.verilator else []) + ["vamsc"]]
        speeds, sums, notes = {}, {}, []
        for t in tools:
            c = int(first)
            sums[t.name, c], took = t.run(c)
            while took < a.target * 0.5 and c < 4_000_000_000:
                c = int(c * min(50, max(2, a.target / max(took, 1e-3))))
                sums[t.name, c], took = t.run(c)
            short = max(c // 10, 1)
            best = {x: min(t.run(x)[1] for _ in range(a.rounds)) for x in (c, short)}
            speeds[t.name] = (c - short) / max(best[c] - best[short], 1e-9)
            notes.append(f"{t.name} {speeds[t.name]:,.0f} cycles/s ({c:,} cycles in {best[c]:.2f} s, built in {t.build:.0f} s)")
        if a.verilator:   # every cycle count either was run at, as far as Verilator takes at most a minute
            limit = speeds["verilator"] * 60
            for (name, c), s in list(sums.items()):
                other = tools[1] if name == "verilator" else tools[0]
                if (c <= limit or name == "verilator") and (other.name, c) not in sums:
                    sums[other.name, c] = other.run(c)[0]
                if (other.name, c) in sums and sums[other.name, c] != sums[name, c]:
                    print(f"{d}: checksums DIFFER after {c} cycles: {name} {sums[name, c]}, {other.name} {sums[other.name, c]}")
                    bad = 1
        ratio = f"  {speeds['vamsc'] / speeds['verilator']:.2f}x" if a.verilator else ""
        print(f"{d}{ratio}  " + "; ".join(notes), flush=True)
    return bad


if __name__ == "__main__":
    sys.exit(main())
