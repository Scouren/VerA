#!/usr/bin/env python3
"""tests/refused/<mode>/*: each file names, on a `//! reject CODE` line, the
diagnostic `vera --<mode>` must refuse it with first. In: the vera executable
and the directory. Out: one BAD line per file that is accepted, refused with
another first code, or dies; exit 1 on any.
Oracle: the clause each file cites; VerA refusing it is a recorded gap (an
`unsup` row), or a rule only this backend checks.

    refused.py <vera> <dir>
    refused.py selftest
"""
import re
import subprocess
import sys
from pathlib import Path

# "emit-rtlil/x.v": "why the product driver misses it". A known row that
# passes fails the run, as does one that names no file.
KNOWN = {}
CODE = re.compile(r"(?:error|warning)\[([EW][0-9]{4})\]")
WANT = re.compile(r"^//! reject ([EW][0-9]{4})$", re.M)


def wanted(text):
    """The code a file must be refused with: its `reject` line's."""
    m = WANT.search(text)
    return m.group(1) if m else None


def verdict(want, returncode, stderr):
    """None when the run refused with `want` first, else the reason."""
    if returncode not in (1, 2, 126):
        return f"exit {returncode}, a refusal exits 1 (2 on the command line, 126 for a stage not built)"
    got = CODE.search(stderr)
    if got is None or got.group(1) != want:
        return f"first code {got.group(1) if got else 'none'}, want {want}"
    return None


def main(vera, root):
    bad = 0
    known = KNOWN
    files = sorted(p for p in Path(root).glob("*/*") if p.suffix in (".v", ".sv", ".va", ".vams"))
    assert files, f"no fixture under {root}"
    for p in files:
        name = f"{p.parent.name}/{p.name}"
        want = wanted(p.read_text())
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
    assert verdict("E1110", 126, "error[E1110]: a .v design") is None  # a stage not built (AA12)
    assert verdict("E1110", 134, "error[E1110]: x") is not None  # died
    assert verdict("E1104", 2, "error[E1104]: a SystemVerilog source") is None
    assert wanted("//! lrm 7.8\n//! reject E1203\n") == "E1203"
    assert wanted("// no marker\n") is None
    print("refused selftest: ok")
    return 0


if __name__ == "__main__":
    args = sys.argv[1:]
    if args == ["selftest"]:
        sys.exit(selftest())
    sys.exit(main(*args))
