#!/usr/bin/env python3
"""Checks the RTLIL that `vamsc --emit=rtlil` writes, without Yosys.

    rtlil_check.py design.il...                         structure only (rtlil_model.check)
    rtlil_check.py --vamsc build/vamsc --cosim a.v b.v  each source: emitted, checked, simulated beside `vamsc --run`
    rtlil_check.py --vamsc build/vamsc --suite tests/rtlil --fuzz 60     what check.sh runs

Co-simulation: the netlist is evaluated by rtlil_model.Sim (its own reading of the cells),
the source by `vamsc --run` with a testbench made here; both get the same random inputs and
every signal of the design that has a name on both sides is compared after every step.

What is compared: a bit that the simulation knows (0 or 1) has to be the same in the netlist
evaluated with four states unless it is unknown there, and, for a `clean` design (no x after
reset), the same in two-state evaluations where everything unknown is 0 and where it is 1.
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import rtlil_gen  # noqa: E402
import rtlil_model as M  # noqa: E402

NAME = re.compile(r"[A-Za-z_]\w*(\[-?\d+\])*(\.[A-Za-z_]\w*(\[-?\d+\])*)*$")
RESET = re.compile(r"rst|reset|set|load|clr|clear", re.I)


class Problem(Exception):
    pass


class Warned(Exception):
    pass


def emit(vamsc, sources, flags=()):
    """(RTLIL text or None, diagnostics)."""
    p = subprocess.run([vamsc, "--emit=rtlil", "-Wno-synth-latch", *flags, *sources], capture_output=True, text=True, timeout=300)
    if p.returncode not in (0, 1):
        raise Problem(f"vamsc ended with status {p.returncode}: {p.stderr[-300:]}")
    if p.returncode == 1 and p.stdout:
        raise Problem("vamsc refused the design but wrote RTLIL")
    return (p.stdout if p.returncode == 0 else None), p.stderr


def controls(flat, top_ports):
    """Input bits that reach a clock, an asynchronous control or a latch enable, with the
    level at which an asynchronous one is off (None: not told)."""
    driver = {}
    for conns in [{"A": r, "Y": l} for l, r in flat.connects] + [c[3] for c in flat.cells if c[0] != "$memwr"]:
        for port in ("Y", "Q", "DATA"):
            for c in conns.get(port, ()):
                if c[0] is not None:
                    driver.setdefault(c[0], []).append(conns)
    inputs = {w: n for n, (w, d, _) in flat.ports.items() if d != "output"}
    found = {}

    def walk(sig, off, seen, direct):
        for c in sig:
            if c[0] is None:
                continue
            if c[0] in inputs:
                for b in range(c[1], c[1] + c[2]):
                    found.setdefault((inputs[c[0]], b), off if direct else None)
                continue
            if c[0] in seen:
                continue
            seen.add(c[0])
            for conns in driver.get(c[0], ()):
                if "CLK" in conns:
                    continue
                for port, s in conns.items():
                    if port not in ("Y", "Q", "DATA"):
                        walk(s, off, seen, False)
    for kind, _, p, conns in flat.cells:
        for port, pol in (("CLK", None), ("ARST", "ARST_POLARITY"), ("ALOAD", "ALOAD_POLARITY"), ("SET", "SET_POLARITY"), ("CLR", "CLR_POLARITY")):
            if port in conns and kind != "$memrd":
                walk(conns[port], 1 - p[pol] if pol else "clock", set(), True)
        if kind == "$dlatch":
            walk(conns["EN"], "clock", set(), True)
    return found


def stimulus(flat, seed, steps, exclusive=False):
    """A list of {input: value}; controls change alone, one bit at a time. `exclusive`: one
    asynchronous control at a time, and nothing but clocks moves while it is active."""
    r = random.Random(seed)
    ctl = controls(flat, None)
    ins = {n: w for n, (_, d, w) in flat.ports.items() if d != "output"}
    data = {n: [b for b in range(w) if (n, b) not in ctl] for n, w in ins.items()}
    now = {n: 0 for n in ins}

    def put(n, b, v):
        now[n] = now[n] & ~(1 << b) | v << b
    for (n, b), off in ctl.items():
        if off in (0, 1):
            put(n, b, off)
    level = {n: 0 if re.search(r"(_n|n|_b|_ni)$", n) else 1 for n in ins if ins[n] == 1 and RESET.search(n)}
    for n, v in level.items():
        now[n] = 1 - v
        if ctl.get((n, 0), 0) is None:
            ctl[(n, 0)] = 1 - v
    out = [dict(now)]
    # Every data input moves once: an `always @*` runs when something it reads has changed.
    for flip in (True, False):
        for n, bits in data.items():
            if n not in level:
                for b in bits:
                    put(n, b, int(flip))
        out.append(dict(now))
    # Resets first, with every clock running.
    for (n, b), off in ctl.items():
        if off in (0, 1):
            put(n, b, 1 - off)
            out.append(dict(now))
            if exclusive:
                put(n, b, off)
                out.append(dict(now))
    for n, v in level.items():
        if data[n]:
            now[n] = v
    clocks = [k for k, off in ctl.items() if off not in (0, 1)]
    for _ in range(3):
        for v in (1, 0):
            for n, b in clocks:
                put(n, b, v)
                out.append(dict(now))
    for (n, b), off in ctl.items():
        if off in (0, 1):
            put(n, b, off)
            out.append(dict(now))
    offs = {k: off for k, off in ctl.items() if off in (0, 1)}
    while len(out) < steps:
        active = [k for k, off in offs.items() if (now[k[0]] >> k[1] & 1) != off] if exclusive else []
        if active:
            n, b = active[0] if r.random() < 0.5 or not clocks else r.choice(clocks)
            put(n, b, 1 - (now[n] >> b & 1))
            out.append(dict(now))
            continue
        if ctl and r.random() < 0.6:
            n, b = r.choice(list(ctl))
            off = ctl[(n, b)]
            if off in (0, 1):
                if now[n] >> b & 1 == off and r.random() < 0.85:
                    continue
            put(n, b, 1 - (now[n] >> b & 1))
        else:
            for n, bits in data.items():
                if not bits:
                    continue
                if n in level:
                    now[n] = level[n] if r.random() < (0.08 if steps < 2000 else 0.0005) else 1 - level[n]
                    continue
                k = r.random()
                v = r.getrandbits(ins[n]) if k < 0.6 else now[n] if k < 0.8 else 0 if k < 0.87 else (1 << ins[n]) - 1 if k < 0.94 else now[n] + 1
                for b in bits:
                    put(n, b, v >> b & 1)
        out.append(dict(now))
    return out


def ident(name):
    return name[1:] if re.fullmatch(r"[A-Za-z_]\w*", name[1:]) else name + " "


def testbench(flat, top, steps, names):
    """The same steps as Verilog; prints the named signals after each."""
    out = ["module rtlil_tb;"]
    conns, late = [], []
    for i, (n, (_, d, w)) in enumerate(flat.ports.items()):
        # The first values by declaration: no process waits for an edge yet when x becomes 0.
        out.append(f"  reg [{w - 1}:0] p{i} = {w}'h{steps[0][n]:x};" if d != "output" else f"  wire [{w - 1}:0] p{i};")
        if d == "inout":
            out.append(f"  wire [{w - 1}:0] w{i};")
            late.append(f"  assign w{i} = p{list(flat.ports).index(n + '$on')} ? p{i} : {w}'bz;")
        if not n.endswith("$on"):
            conns.append(f".{ident(n)}({'w' if d == 'inout' else 'p'}{i})")
    ports = {n: i for i, n in enumerate(flat.ports)}
    out += late
    out.append(f"  {ident(top)} dut ({', '.join(conns)});")
    show = f'$display("{" ".join(["%b"] * len(names))}"' + "".join(", " + (f"{'w' if flat.ports[chr(92) + n][1] == 'inout' else 'p'}{ports[chr(92) + n]}" if chr(92) + n in ports else "dut." + re.sub(r"[A-Za-z_]\w*", lambda m: "\\" + m.group() + " ", n)) for n in names) + ");"
    out += ["  task show; " + show + " endtask", "  initial begin"]
    last = steps[0]
    for s in steps:
        sets = [f"p{ports[n]} = {flat.ports[n][2]}'h{v:x};" for n, v in s.items() if last.get(n) != v]
        last = s
        out.append("    " + " ".join(sets) + " #1000 show;")
    out += ["  end", "endmodule"]
    return "\n".join(out) + "\n"


def cosim(vamsc, sources, seed=1, steps=200, clean=False, flags=(), text=None, verbose=False, warned_ok=True, exclusive=False):
    """Compares one design with its netlist; returns a short account."""
    if text is None:
        text, diags = emit(vamsc, sources, flags)
        if text is None:
            raise Problem("refused: " + first_error(diags))
        if "VA1602" in diags and not warned_ok:
            raise Warned("simulation and netlist differ, says the compiler")
    design = M.parse(text)
    bad = M.check(design)
    if bad:
        raise Problem("; ".join(bad[:4]))
    top = design.top()
    source_top = design.modules[top].attrs.get("\\hdlname", top)
    flat = M.Flat(design, top)
    four = M.Sim(flat, four=True)
    loops = M.bit_loops(four.loops)
    if loops:
        raise Problem(f"combinational loop through {loops[0][:4]}")
    given = stimulus(flat, seed, steps, exclusive)
    # `w$net`, `m$1[0]`: the source has another object of that name, an escaped one or a port.
    twice = {re.sub(r"\$(net|\d+)(?=\[|$)", "", n) for n in flat.names if "$" in n}
    names = [n[1:] for n in flat.names if n[0] == "\\" and NAME.fullmatch(n[1:]) and "genblk" not in n and "$" not in n and n not in twice][:600]
    if not names:
        raise Problem("nothing to compare")
    run_flags = [f for f in flags if not f.startswith("--top")]
    with tempfile.TemporaryDirectory() as tmp:
        tb = os.path.join(tmp, "rtlil_tb.v")
        while True:
            with open(tb, "w") as f:
                f.write(testbench(flat, source_top, given, names))
            p = subprocess.run([vamsc, "--run", "-w", "--top=rtlil_tb", *run_flags, *sources, tb], capture_output=True, text=True, timeout=600)
            # The name of a port may differ from its net's (`.sel(s)`): no signal by that name.
            missing = {m for m in re.findall(r"cannot resolve the hierarchical name `dut\.([^`]*)`", p.stderr) if m in names}
            if not missing:
                break
            names = [n for n in names if n not in missing]
    rows = [l.split(" ") for l in p.stdout.split("\n") if re.fullmatch(r"[01xz ]+", l) and l.count(" ") == len(names) - 1]
    if p.returncode or len(rows) != len(given):
        raise Problem(f"the simulation ended with status {p.returncode} after {len(rows)} of {len(given)} steps: {p.stderr[:400]}")
    sims = [("four-state", four)] + ([("unknown = 0", M.Sim(flat, fill=0)), ("unknown = 1", M.Sim(flat, fill=1))] if clean else [])
    warm = 0
    if clean:   # from the first step on which the simulation knows everything
        warm = next((i for i, row in enumerate(rows) if not any(c in v for n, v in zip(names, row) if not n.startswith("sink") for c in "xz")), len(rows))
    known = 0
    for i, (step, row) in enumerate(zip(given, rows)):
        for kind, s in sims:
            s.step({n[1:]: v for n, v in step.items()})
            if kind != "four-state" and i < warm:
                continue
            if i < 2:   # an `always @*` has not run where nothing it reads has changed yet
                continue
            for n, want in zip(names, row):
                v, x = s.read(n)
                w = len(want)
                got = format(v, f"0{w}b")
                unknown = format(x, f"0{w}b")
                for k in range(w):
                    if want[k] in "01" and unknown[k] == "0":
                        known += 1
                        if want[k] != got[k]:
                            state = differing(s, names, row) if verbose else f"inputs {step}"
                            raise Problem(f"step {i} ({kind}): `{n}` is {want} in the simulation, {got} in the netlist; {state}")
    if known == 0:
        raise Problem("no bit was ever known on both sides")
    return f"{len(design.modules)} modules, {len(flat.cells)} cells, {len(names)} signals, {len(rows)} steps, {known} bits"


def differing(s, names, row):
    out = []
    for n, want in zip(names, row):
        v, x = s.read(n)
        got = "".join("x" if u == "1" else b for b, u in zip(format(v, f"0{len(want)}b"), format(x, f"0{len(want)}b")))
        differs = any(a in "01" and b in "01" and a != b for a, b in zip(want, got))
        out.append(f"{'*' if differs else ''}{n}={want}" + (f"({got})" if differs else ""))
    return " ".join(out)


def first_error(diags):
    m = re.search(r"error(\[\w+\])?: .*", diags)
    return m.group() if m else diags[:200]


def suite(root, vamsc):
    """Goldens of tests/rtlil: read back; the accepted ones co-simulated."""
    failed = count = 0
    for name in sorted(os.listdir(root)):
        if not name.endswith(".out.golden"):
            continue
        base = os.path.join(root, name[:-len(".out.golden")])
        source = next((base + e for e in (".v", ".vams", ".va") if os.path.exists(base + e)), None)
        with open(os.path.join(root, name)) as f:
            text = f.read()
        if source is None:
            print(f"{name}: no source")
            failed += 1
            continue
        with open(source) as f:
            head = f.read()
        refused = re.search(r"^//@ exit: 1", head, re.M)
        count += 1
        try:
            il = text.split("--- diagnostics ---")[0]
            if refused:
                if "module \\" in il:
                    raise Problem("a refused design has RTLIL")
                continue
            design = M.parse(il)
            bad = M.check(design, unknown_ok="no-definition" in head)
            if bad:
                raise Problem("; ".join(bad[:4]))
            how = re.search(r"^// cosim: (.*)$", head, re.M)
            how = how.group(1) if how else "clean"
            if vamsc and not how.startswith("none"):
                for seed in (1, 2):
                    cosim(vamsc, [source], seed, 300, clean="weak" not in how, exclusive="exclusive" in how, flags=[w for w in how.split() if w[0] == "-"])
        except (Problem, M.Bad) as e:
            print(f"{base}: {e}")
            failed += 1
    print(f"{count} files of {root}: {failed} failed")
    return failed


def fuzz(vamsc, first, count, steps, keep):
    failed = refused = warned = 0
    for seed in range(first, first + count):
        text = rtlil_gen.design(seed)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, f"fuzz{seed}.v")
            with open(path, "w") as f:
                f.write(text)
            try:
                cosim(vamsc, [path], seed, steps, True, ["--top=dut", "--std=1364-2005"], warned_ok=False)
            except Warned:
                warned += 1
            except (Problem, M.Bad, subprocess.TimeoutExpired) as e:
                failed += 1
                refused += str(e).startswith("refused")
                print(f"seed {seed}: {e}")
                if keep:
                    with open(os.path.join(keep, f"fuzz{seed}.v"), "w") as f:
                        f.write(text)
    print(f"{count} random designs from seed {first}: {failed} failed ({refused} of them refused), {warned} not compared (VA1602)")
    return failed


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*")
    ap.add_argument("--vamsc")
    ap.add_argument("--suite")
    ap.add_argument("--cosim", action="store_true")
    ap.add_argument("--clean", action="store_true", help="with --cosim: compare two-state evaluations too")
    ap.add_argument("--fuzz", type=int, default=0)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--steps", type=int, default=120)
    ap.add_argument("--exclusive", action="store_true", help="with --cosim: asynchronous controls one at a time")
    ap.add_argument("--verbose", action="store_true", help="with --cosim: every signal at the first difference")
    ap.add_argument("--keep", help="directory for random designs that fail")
    ap.add_argument("--flag", action="append", default=[], help="an option for vamsc")
    a = ap.parse_args()
    failed = 0
    if a.suite:
        failed += suite(a.suite, a.vamsc)
    if a.fuzz:
        failed += fuzz(a.vamsc, a.seed, a.fuzz, a.steps, a.keep)
    for f in a.files:
        try:
            if a.cosim:
                print(f"{f}: {cosim(a.vamsc, [f], a.seed, a.steps, a.clean, a.flag, verbose=a.verbose, exclusive=a.exclusive)}")
            else:
                with open(f) as h:
                    d = M.parse(h.read())
                bad = M.check(d, unknown_ok=True)
                print(f"{f}: " + ("; ".join(bad[:10]) if bad else f"{len(d.modules)} modules are well formed"))
                failed += bool(bad)
        except (Problem, M.Bad, subprocess.TimeoutExpired) as e:
            print(f"{f}: {e}")
            failed += 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
