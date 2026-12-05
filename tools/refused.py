#!/usr/bin/env python3
"""tests/refused/<mode>/*: each file names, on a `//! reject CODE` line, the
diagnostic `vera --<mode>` must refuse it with first. In: the vera executable
and the directory. Out: one BAD line per file that is accepted, refused with
another first code, or dies; exit 1 on any.
Oracle: the clause each file cites; VerA refusing it is a recorded gap (an
`unsup` row), or a rule only this backend checks.

    refused.py [--next] <vera> <dir>
    refused.py selftest

`--next` (the new driver, before C2): a file's `//! reject-next CODE` line,
when it has one, names the code instead (the same verdict, reached earlier
by the new driver: rest.md NX8).
"""
import re
import subprocess
import sys
from pathlib import Path

# "emit-rtlil/x.v": "why the product driver misses it". A known row that
# passes fails the run, as does one that names no file.
KNOWN = {}
# The same, for the old driver only (no `--next`): a refusal the new one
# adds that the old one lacks.
KNOWN_OLD = {
    "run/range_bound_reads_a_parameter.va": "the old device leaves a range bound that reads a parameter unchecked (VD-125)",
}
CODE = re.compile(r"(?:error|warning)\[([EW][0-9]{4})\]")
WANT = re.compile(r"^//! reject ([EW][0-9]{4})$", re.M)
WANT_NEXT = re.compile(r"^//! reject-next ([EW][0-9]{4})$", re.M)


def wanted(text, nxt):
    """The code a file must be refused with: its `reject-next` under `nxt`, else its `reject`."""
    m = (nxt and WANT_NEXT.search(text)) or WANT.search(text)
    return m.group(1) if m else None


def verdict(want, returncode, stderr):
    """None when the run refused with `want` first, else the reason."""
    if returncode not in (1, 2):
        return f"exit {returncode}, a refusal exits 1 (2 on the command line)"
    got = CODE.search(stderr)
    if got is None or got.group(1) != want:
        return f"first code {got.group(1) if got else 'none'}, want {want}"
    return None


def main(vera, root, nxt=False):
    bad = 0
    known = KNOWN if nxt else KNOWN | KNOWN_OLD
    files = sorted(p for p in Path(root).glob("*/*") if p.suffix in (".v", ".sv", ".va", ".vams"))
    assert files, f"no fixture under {root}"
    for p in files:
        name = f"{p.parent.name}/{p.name}"
        want = wanted(p.read_text(), nxt)
        assert want, f"{name}: no `//! reject CODE` line"
        r = subprocess.run([vera, f"--{p.parent.name}", str(p)], capture_output=True, text=True, timeout=120)
        why = verdict(want, r.returncode, r.stderr)
        if (why is None) == (name in known):
            print(f"BAD {name}: {why or 'passes, drop its KNOWN row'}")
            bad += 1
    for name in known.keys() - {f"{p.parent.name}/{p.name}" for p in files}:
        print(f"BAD {name}: a KNOWN row names no file")
        bad += 1
    print(f"refused: {len(files)} files, {bad} bad")
    return 1 if bad else 0


def selftest():
    assert verdict("E1206", 1, "error[E1206]: a task") is None
    assert verdict("E1206", 1, "error[E1224]: x\nerror[E1206]: y") is not None  # another code first
    assert verdict("E1206", 0, "") is not None  # accepted
    assert verdict("E1206", 126, "error: not built") is not None  # no code
    assert verdict("E1104", 2, "error[E1104]: a SystemVerilog source") is None
    both = "//! reject E1238\n//! reject-next E1100\n"
    assert wanted(both, False) == "E1238" and wanted(both, True) == "E1100"
    assert wanted("//! reject E1203\n", True) == "E1203"  # no reject-next: the reject line
    print("refused selftest: ok")
    return 0


if __name__ == "__main__":
    args = sys.argv[1:]
    if args == ["selftest"]:
        sys.exit(selftest())
    nxt = args[:1] == ["--next"]
    sys.exit(main(*args[nxt:], nxt=nxt))
