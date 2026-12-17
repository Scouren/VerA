#!/usr/bin/env python3
"""Check the judge, not the compiler: feed run.py a scripted fake vamsc and a
tiny synthetic suite, and require the verdict each case must get.

    python3 tools/conformance/selftest.py

The real vamsc cannot reach most verdicts today (it passes nothing), so
without this the rules for `pass` would never have run. A fixture's behaviour
is chosen by a `// fake: <mode>` line that only the fake compiler reads.
Exits 0 when every verdict is the expected one.
"""
import os
import stat
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))

FAKE = r'''#!/usr/bin/env python3
import json, os, re, signal, sys, time
args = sys.argv[1:]
inputs, lang, emit, skip = [], "", False, False
for i, a in enumerate(args):
    if skip:
        skip = False
        continue
    if a in ("-x", "-I", "-j", "-o", "-D"):
        if a == "-x":
            lang = args[i + 1]
        skip = True
    elif a.startswith("--emit"):
        emit = True
    elif not a.startswith("-"):
        inputs.append(a)
text = open(inputs[0]).read()
mode = (re.search(r"// fake: (\S+)", text) or [None, "accept"])[1]
want_lang = re.search(r"// lang: (\S+)", text)

def diag(code, message, severity="error", stage="parse"):
    sys.stderr.write(json.dumps({"code": code, "severity": severity, "stage": stage, "message": message,
        "spans": [{"file": inputs[0], "line": 1, "column": 1, "end_line": 1, "end_column": 2, "primary": True}],
        "notes": [], "fixits": [], "expansion": []}) + "\n")

if want_lang and want_lang[1] != lang:
    sys.stderr.write("fake: expected -x %s, got %s\n" % (want_lang[1], lang))
    sys.exit(2)
if mode == "need2" and len(inputs) != 2:
    diag("VA0501", "cannot find module `other` to instantiate", stage="elab")
    sys.exit(1)
if mode == "reject":
    diag("VA0201", "expected `;`, found `=`")
    sys.exit(1)
if mode == "notimpl":
    diag("VA0208", "keyword `for` is reserved by the language but not implemented yet")
    sys.exit(1)
if mode == "crash":
    os.kill(os.getpid(), signal.SIGSEGV)
if mode == "ice":
    sys.stderr.write("vamsc: internal compiler error: fake\n")
    os.abort()
if mode == "hang":
    time.sleep(120)
if mode == "verify":
    diag("VA0901", "internal error: AMIR failed verification after `dce`: fake", "fatal", "lower")
    sys.exit(1)
if mode == "warn":
    diag("VA0315", "variable `x` is never read", "warning", "sema")
if emit and mode == "emit-crash":
    os.kill(os.getpid(), signal.SIGSEGV)
if emit and mode == "emit-nothing":
    diag("VA0904", "nothing to generate code for", stage="emit")
    sys.exit(1)
sys.exit(0)
'''

# name -> (content, expected verdict or None when it must not be a test)
RUN = "//! lrm 1.1\n//! bias V(a) = 1\n"
SUITE = {
    "include/check.vh": ("//! lrm 9.9\n", None),
    "verilog-a/ch01/legal_run.va": (RUN + "// lang: verilog-a\n", "accepted-unverified"),
    "verilog-a/ch01/legal_warns.va": (RUN + "// fake: warn\n", "accepted-unverified"),
    "verilog-a/ch01/legal_refused.va": (RUN + "// fake: reject\n", "fail"),
    "verilog-a/ch01/legal_checks.va": ("//! lrm 1.1\nmodule m; `CHECK(1) endmodule\n", "accepted-unverified"),
    "verilog-a/ch01/accept_only.va": ("//! lrm 1.1:2\n", "pass"),
    "verilog-a/ch01/accept_only_refused.va": ("//! lrm 1.1\n// fake: reject\n", "fail"),
    "verilog-a/ch01/bad_rejected.va": ("//! lrm-reject 1.2\n//! reject E1\n//! neighbour legal_run.va\n// fake: reject\n", "pass"),
    "verilog-a/ch01/bad_reject_only_rejected.va": ("//! reject-only E1\n//! neighbour ../ch01/legal_run.va\n// fake: reject\n", "pass"),
    "verilog-a/ch01/bad_no_twin_rejected.va": ("//! reject E1\n// fake: reject\n", "rejected-unverified"),
    "verilog-a/ch01/bad_twin_refused_rejected.va": ("//! reject E1\n//! neighbour legal_refused.va\n// fake: reject\n", "rejected-unverified"),
    "verilog-a/ch01/bad_second_twin_rejected.va": ("//! reject E1\n//! neighbour legal_refused.va\n//! neighbour legal_run.va\n// fake: reject\n", "pass"),
    "verilog-a/ch01/bad_notimpl_rejected.va": ("//! reject E1\n//! neighbour legal_run.va\n// fake: notimpl\n", "rejected-unverified"),
    "verilog-a/ch01/bad_accepted_rejected.va": ("//! reject E1\n//! neighbour legal_run.va\n", "fail"),
    "verilog-a/ch01/bad_twin_is_reject_rejected.va": ("//! reject E1\n//! neighbour bad_rejected.va\n// fake: reject\n", "rejected-unverified"),
    "verilog-a/ch01/bad_twin_missing_rejected.va": ("//! reject E1\n//! neighbour no_such_file.va\n// fake: reject\n", "rejected-unverified"),
    "verilog-a/ch01/bad_twin_outside_rejected.va": ("//! reject E1\n//! neighbour ../../../outside.va\n// fake: reject\n", "rejected-unverified"),
    "verilog-a/ch01/bad_crash_rejected.va": ("//! reject E1\n//! neighbour legal_run.va\n// fake: crash\n", "crash"),
    "verilog-a/ch01/bad_hang_rejected.va": ("//! reject E1\n//! neighbour legal_run.va\n// fake: hang\n", "timeout"),
    "verilog-a/ch01/crash.va": (RUN + "// fake: crash\n", "crash"),
    "verilog-a/ch01/ice.va": (RUN + "// fake: ice\n", "crash"),
    "verilog-a/ch01/verify.va": (RUN + "// fake: verify\n", "crash"),
    "verilog-a/ch01/emit_crash.va": (RUN + "// fake: emit-crash\n", "crash"),
    "verilog-a/ch01/emit_nothing.va": (RUN + "// fake: emit-nothing\n", "accepted-unverified"),
    "verilog-a/ch01/reject_run.va": ("//! reject-run fails at run time\n", "accepted-unverified"),
    "verilog-a/ch01/reject_run_refused.va": ("//! reject-run fails at run time\n// fake: reject\n", "fail"),
    "verilog-a/ch01/helper.va": ("// a helper: no directive, so not a test\n// fake: crash\n", None),
    "verilog/09_x/transcript.v": ("// lang: verilog\nmodule m; endmodule\n", "accepted-unverified"),
    "verilog/09_x/transcript.expected.txt": ("PASSED\n", None),
    "verilog/09_x/two_files.v": ("//! inherited IEEE 1364-2005 12.1\n//@ files other.v\n//! stdout ok\n// fake: need2\n", "accepted-unverified"),
    "verilog/09_x/other.v": ("module other; endmodule\n", None),
    "verilog/pli/app.c": ("//! design app.v\nint main(void) { return 0; }\n", "unsupported"),
    "verilog/pli/app.v": ("//! inherited IEEE 1364-2005 27.1\nmodule m; endmodule\n", "unsupported"),
    "verilog/pli/not_an_app.c": ("//! lrm 1.1\n", None),
    "verilog-ams/ch07/mixed.va": (RUN + "// lang: verilog-ams\n", "accepted-unverified"),
    "spice/annex_e.va": (RUN + "// lang: verilog-ams\n", "accepted-unverified"),
    "netlist/op/deck.sp": ("* a deck\n.end\n", "unsupported"),
    "netlist/op/deck.expected.json": ("{}\n", None),
    "netlist/op/model.va": ("// loaded by the deck; no directive\n", None),
}
OUTSIDE = "//! lrm 1.1\n//! bias V(a) = 1\n"       # a legal file outside tests/: never a twin


def main():
    bad = 0
    with tempfile.TemporaryDirectory(prefix="vamsc-conformance-selftest.") as tmp:
        suite = os.path.join(tmp, "suite")
        for name, (content, _) in SUITE.items():
            path = os.path.join(suite, "tests", name)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, "w") as f:
                f.write(content)
        with open(os.path.join(suite, "outside.va"), "w") as f:
            f.write(OUTSIDE)
        fake = os.path.join(tmp, "bin", "vamsc")
        os.makedirs(os.path.dirname(fake))
        os.makedirs(os.path.join(tmp, "stdlib"))
        with open(fake, "w") as f:
            f.write(FAKE)
        os.chmod(fake, os.stat(fake).st_mode | stat.S_IXUSR)
        tsv = os.path.join(tmp, "out.tsv")
        base = [sys.executable, os.path.join(HERE, "run.py"), "--vamsc", fake, "--suite", suite,
                "--timeout", "3", "--jobs", "4", "--quiet"]
        p = subprocess.run(base + ["--tsv", tsv], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if p.returncode != 0:
            print("selftest: run.py exited %d\n%s" % (p.returncode, p.stderr))
            return 1
        sys.path.insert(0, HERE)
        from run import read_tsv
        got = {r["path"]: r for r in read_tsv(tsv)}
        for name, (_, want) in sorted(SUITE.items()):
            have = got.get(name, {}).get("verdict")
            if have != want:
                bad += 1
                print("BAD  %-50s want %s, got %s  (%s)" % (name, want, have, got.get(name, {}).get("detail", "")))
        for name in got:
            if name not in SUITE:
                bad += 1
                print("BAD  %s was run but is not in the table" % name)
        # The columns a reader relies on.
        r = got.get("verilog-a/ch01/bad_rejected.va", {})
        checks = [(r.get("clause") == "lrm:1.2", "clause of a lrm-reject line"),
                  (r.get("expected") == "reject" and r.get("got") == "rejected", "expected/got of a reject fixture"),
                  (r.get("code") == "VA0201", "first diagnostic code"),
                  (got.get("verilog/09_x/two_files.v", {}).get("clause") == "1364:12.1", "clause of an inherited line"),
                  (got.get("verilog-a/ch01/accept_only.va", {}).get("clause") == "lrm:1.1:2", "sentence citation"),
                  (got.get("verilog/pli/app.v", {}).get("language") == "vpi", "a VPI application's design is vpi"),
                  ("emit" in got.get("verilog-a/ch01/emit_crash.va", {}).get("detail", ""), "an emit-step crash says so"),
                  (got.get("verilog-a/ch01/bad_notimpl_rejected.va", {}).get("detail", "").startswith("refused as not implemented"),
                   "a not-implemented refusal is named")]
        for ok, what in checks:
            if not ok:
                bad += 1
                print("BAD  " + what)
        # --filter runs a subset and still finds the twin outside it; --compare sees no change in it.
        p = subprocess.run(base + ["--filter", "bad_rejected", "--compare", tsv], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
        if p.returncode != 0 or "PARTIAL RUN" not in p.stdout or "0 regressed" not in p.stdout:
            bad += 1
            print("BAD  --filter/--compare: exit %d\n%s" % (p.returncode, p.stdout[-600:]))
        # A regression is reported and fails the run.
        with open(tsv) as f:
            text = f.read().replace("bad_no_twin_rejected.va\tverilog-a\t\treject\trejected\trejected-unverified",
                                    "bad_no_twin_rejected.va\tverilog-a\t\treject\trejected\tpass")
        old = os.path.join(tmp, "old.tsv")
        with open(old, "w") as f:
            f.write(text)
        p = subprocess.run(base + ["--compare", old], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if p.returncode != 1 or "REGRESSED verilog-a/ch01/bad_no_twin_rejected.va" not in p.stdout:
            bad += 1
            print("BAD  --compare did not report the regression: exit %d\n%s" % (p.returncode, p.stdout[-600:]))
        # report.py renders this result.
        p = subprocess.run([sys.executable, os.path.join(HERE, "report.py"), tsv], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
        if p.returncode != 0 or "## The gap list" not in p.stdout:
            bad += 1
            print("BAD  report.py: exit %d\n%s" % (p.returncode, p.stderr[-600:]))
    print("selftest: %d case(s), %d wrong" % (sum(1 for _, w in SUITE.values() if w), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
