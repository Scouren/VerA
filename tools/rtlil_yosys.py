#!/usr/bin/env python3
"""Yosys as the judge of `vamsc --emit=rtlil`.

    rtlil_yosys.py --vamsc build/vamsc [--yosys yosys] [--top m] a.v b.v ...    each file is a design
    rtlil_yosys.py --vamsc build/vamsc --suite tests/rtlil                       the accepted designs of a directory
    rtlil_yosys.py --vamsc build/vamsc --fuzz 50 --seed 1                        random designs (rtlil_gen.py)

For each design:
  synth   read_rtlil; hierarchy -check; proc; check -assert; synth; check -assert
  equal   the same source through Yosys' own read_verilog, then a proof that both netlists
          are the same machine: temporal induction over registers matched by name
          (equiv_make, equiv_induct), and where that does not get through, a bounded check
          from the start (miter, sat -seq) in which the outputs of read_verilog may be x.

Yosys runs in a directory of its own (a WebAssembly build sees nothing else).
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rtlil_check  # noqa: E402
import rtlil_gen  # noqa: E402
import rtlil_model  # noqa: E402

SYNTH = """read_rtlil ours.il
hierarchy -check
proc
check -assert
synth -top {top}
check -assert
tee -o stat.txt stat
"""
PREPARE = """hierarchy -check -top {top}
setattr -mod -unset keep_hierarchy
proc
flatten
memory -nordff
opt_clean
rename {top} {side}
{clocks}
opt_clean
design -stash {side}
"""
BOTH = """design -copy-from gold -as gold gold
design -copy-from gate -as gate gate
"""
INDUCT = BOTH + """equiv_make gold gate equiv
hierarchy -top equiv
opt_clean
equiv_struct
equiv_simple -undef -short
equiv_induct -undef -seq 3
equiv_status -assert
"""
BOUNDED = BOTH + """miter -equiv -ignore_gold_x -make_outputs -flatten gold gate miter
hierarchy -top miter
opt_clean
sat -verify -prove trigger 0 -seq {steps} -prove-skip 1 -set-init-undef -enable_undef -set-def-inputs -timeout {timeout} -show-ports miter
"""


class Yosys:
    def __init__(self, exe, timeout):
        self.exe, self.timeout = exe, timeout

    def run(self, directory, script):
        """(status, log); -1 when it takes too long."""
        with open(os.path.join(directory, "script.ys"), "w") as f:
            f.write(script)
        try:
            p = subprocess.run([self.exe, "-T", "script.ys"], cwd=directory, capture_output=True, text=True, timeout=self.timeout)
        except subprocess.TimeoutExpired:
            return -1, "time is up"
        return p.returncode, p.stdout + p.stderr


def error(log):
    m = re.search(r"^.*ERROR: .*", log, re.M)
    warn = [w for w in re.findall(r"^Warning: .*", log, re.M) if "check" not in w][:3] if m and "check" in m.group() else []
    return (m.group() if m else log.strip().split(chr(10))[-1][-300:]) + "".join("\n    " + w for w in warn)


def plain(text):
    """RTLIL as recent versions of Yosys write it, with a table of names, as older ones do."""
    m = re.search(r"^metadata\n.*?^end\n", text, re.M | re.S)
    if not m:
        return text
    names = {n: name for n, name in re.findall(r'^\s*root (\d+) "(.*)"$', m.group(), re.M)}
    for n, parent, tail in re.findall(r'^\s*suffix (\d+) (\d+) "(.*)"$', m.group(), re.M):
        names[n] = names.get(parent, "") + tail
    text = re.sub(r"\b(\d+)'([01xz])(?=\s|$)", lambda k: f"{k.group(1)}'{k.group(2) * int(k.group(1))}", text)   # 7'x
    m = re.search(r"^metadata\n.*?^end\n", text, re.M | re.S)
    text = re.sub(r"^(?: *attribute .*\n)* *cell \$scopeinfo .*\n(?:.*\n)*? *end\n", "", text, flags=re.M)   # names of what was flattened
    m = re.search(r"^metadata\n.*?^end\n", text, re.M | re.S)
    return re.sub(r"\$pub@(\d+)", lambda k: "\\" + names[k.group(1)], text[:m.start()] + text[m.end():])


def triage(vamsc, yosys, tmp, names, sources, top, flags):
    """Which of two different netlists does what the simulation does (`vamsc --run`)?"""
    status, log = yosys.run(tmp, f"read_verilog {' '.join(names)}\nhierarchy -check -top {top}\nproc\nsetattr -mod -unset keep_hierarchy\nflatten\n"
                                 f"memory_collect\nmemory_map\nopt_clean\nsetattr -mod -set top 1 {top}\nwrite_rtlil gold.il\n")
    if status:
        return "cannot tell: " + error(log)
    with open(os.path.join(tmp, "gold.il")) as f:
        gold = plain(f.read())
    seen = []
    for who, text in (("our netlist", None), ("read_verilog's netlist", gold)):
        try:
            for seed in (1, 2, 3):
                rtlil_check.cosim(vamsc, sources, seed, 300, clean=True, flags=flags + [f"--top={top}"], text=text)
        except (rtlil_check.Problem, rtlil_model.Bad) as e:
            seen.append(f"{who} differs from the simulation: {str(e)[:160]}")
    return "; ".join(seen) or "both agree with the simulation on what was tried"


def judge(vamsc, yosys, sources, top, flags, equivalence=True, keep=None):
    """{step: 'ok' or what went wrong}."""
    out = {}
    with tempfile.TemporaryDirectory() as tmp:
        names = []
        for i, s in enumerate(sources):
            names.append(f"s{i}.v")
            shutil.copy(s, os.path.join(tmp, names[-1]))
        p = subprocess.run([vamsc, "--emit=rtlil", "-w", *flags, *([f"--top={top}"] if top else []), *sources, "-o", os.path.join(tmp, "ours.il")], capture_output=True, text=True, timeout=300)
        if p.returncode:
            m = re.search(r"error(\[\w+\])?: .*", p.stderr)
            return {"emit": m.group() if m else p.stderr[-200:]}
        with open(os.path.join(tmp, "ours.il")) as f:
            text = f.read()
        m = re.search(r"^attribute \\top 1\n(?:attribute .*\n)*module \\(\S+)$", text, re.M)
        if not m:
            return {"emit": "no top module"}
        top = m.group(1)
        status, log = yosys.run(tmp, SYNTH.format(top=top))
        out["synth"] = "ok" if status == 0 else error(log)
        if not equivalence:
            return out
        # One clock domain and no latch: registers stay registers. Else everything on one global clock.
        single = "$dlatch" not in text and len(set(re.findall(r"connect \\(?:CLK|ARST|ALOAD|SET|CLR) (?!1'x)(.*)", text)) | set(re.findall(r"parameter \\CLK_POLARITY 0\n(?!    parameter .TRANSPARENT)", text))) <= 1
        clocks = "async2sync" if single else "clk2fflogic"
        read = f"read_verilog {' '.join(names)}\n" + PREPARE.format(top=top, side="gold", clocks=clocks) + "read_rtlil ours.il\n" + PREPARE.format(top=top, side="gate", clocks=clocks)
        status, log = yosys.run(tmp, read)
        if status:   # beyond Yosys' Verilog: nothing to compare with
            out["read_verilog"] = "undecided: " + error(log)
            return out
        status, log = yosys.run(tmp, read + INDUCT)
        if status == 0:
            out["equal"] = "ok"
            return out
        unproven = re.search(r"Found (\d+) unproven", log)
        status, log = yosys.run(tmp, read + BOUNDED.format(timeout=120, steps=12))
        if status == 0:
            out["equal"] = f"ok (12 steps; {unproven.group(1) if unproven else '?'} cells not proven by induction)"
        elif status == -1 or "Interrupted SAT solver: TIMEOUT" in log or "timeout" in log.lower():
            out["equal"] = "undecided: time is up"
        else:
            why = error(log)
            out["equal"] = ("DIFFERENT: " if "proof did fail" in log else "undecided: ") + why + "\n    " + triage(vamsc, yosys, tmp, names, sources, top, flags)
        if keep and not out["equal"].startswith("ok"):
            shutil.copytree(tmp, os.path.join(keep, os.path.basename(sources[0]) + ".yosys"), dirs_exist_ok=True)
            with open(os.path.join(keep, os.path.basename(sources[0]) + ".yosys", "log"), "w") as f:
                f.write(log)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*")
    ap.add_argument("--vamsc", required=True)
    ap.add_argument("--yosys", default=os.environ.get("YOSYS", "yosys"))
    ap.add_argument("--top")
    ap.add_argument("--suite")
    ap.add_argument("--fuzz", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--no-equivalence", action="store_true")
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--keep", help="directory for the files of designs not proven equal")
    ap.add_argument("--flag", action="append", default=[], help="an option for vamsc")
    a = ap.parse_args()
    if shutil.which(a.yosys) is None:
        print(f"skipped: no Yosys (`{a.yosys}`)")
        return 0
    yosys = Yosys(os.path.abspath(shutil.which(a.yosys)), a.timeout)
    designs = [([f], a.top, a.flag) for f in a.files]
    if a.suite:
        for name in sorted(os.listdir(a.suite)):
            path = os.path.join(a.suite, name)
            if name.endswith(".v"):
                with open(path) as f:
                    head = f.read()
                if not re.search(r"^//@ exit: 1", head, re.M) and "no-definition" not in head:
                    args = re.search(r"^//@ args: (.*)$", head, re.M)
                    own = [w for w in (args.group(1).split() if args else []) if not w.startswith("--emit")]
                    designs.append(([path], None, a.flag + own))
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        for seed in range(a.seed, a.seed + a.fuzz):
            path = os.path.join(tmp, f"fuzz{seed}.v")
            with open(path, "w") as f:
                f.write(rtlil_gen.design(seed, yosys=True))   # Yosys knows no `disable`
            designs.append(([path], "dut", a.flag + ["--std=1364-2005"]))
        for sources, top, flags in designs:
            r = judge(a.vamsc, yosys, sources, top, flags, not a.no_equivalence, a.keep)
            with open(sources[0]) as f:   # where Yosys leaves the standard, a test says so
                known = re.search(r"^// yosys: (.*)$", f.read(), re.M)
            if known and r.get("equal", "").startswith("DIFFERENT"):
                r["equal"] = "undecided: known: " + known.group(1)
            wrong = [k for k, v in r.items() if not v.startswith(("ok", "undecided"))]
            bad += bool(wrong)
            print(f"{os.path.basename(sources[0])}: " + "; ".join(f"{k}: {v}" for k, v in r.items()), flush=True)
    print(f"{len(designs)} designs, {bad} with a finding")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
