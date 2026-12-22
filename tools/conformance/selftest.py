#!/usr/bin/env python3
"""Check the judge, not the compiler: feed run.py a scripted fake vamsc and a
tiny synthetic suite, and require the verdict each case must get.

    python3 tools/conformance/selftest.py

The real vamsc cannot reach every verdict on demand, so without this some
rules of the judge would never run. A fixture's behaviour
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
run = "--run" in args and "--stop-after=elab" not in args   # a Verilog compile is `--run --stop-after=elab`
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

if run and mode == "need2" and len(inputs) != 2:
    sys.stderr.write("fake: --run was not given the `//@ files` sources\n")
    sys.exit(1)
if run:
    # `vamsc --run`: the transcript and the exit status are what run.py judges.
    how = (re.search(r"// fake-run: (\S+)", text) or [None, "silent"])[1]
    if how == "ok":
        print("a got=1 want=1 ok=1")
    elif how == "two":
        print("a got=1 want=1 ok=1\nb got=2 want=2 ok=1")
    elif how == "ok0":
        print("a got=1 want=1 ok=1\nb got=2 want=3 ok=0")
    elif how == "gold":
        print("PASSED")
    elif how == "skip":
        sys.stderr.write("fake: --run: directive `//! noise` is not supported\n")
        sys.exit(77)
    elif how == "exit1":
        sys.stderr.write("error: the run refuses this\n")
        sys.exit(1)
    elif how == "crash":
        os.kill(os.getpid(), signal.SIGSEGV)
    elif how == "hang":
        time.sleep(120)
    sys.exit(0)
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
if emit and mode == "emit-unimpl":
    diag("VA0902", "code generation for system task `$strobe` (module `m`) is not implemented yet", stage="emit")
    sys.exit(1)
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
    "verilog-a/ch01/legal_checks.va": ("//! lrm 1.1\nmodule m; `CHECK(1) endmodule\n// fake-run: ok\n", "pass"),
    # The run is judged as conform.c judges it: self-checks, their count, the exit status, a gold transcript.
    "verilog-a/ch02/run_ok0.va": (RUN + "`CHECK(1)\n// fake-run: ok0\n", "fail"),
    "verilog-a/ch02/run_prints_nothing.va": (RUN + "`CHECK(1)\n", "fail"),
    "verilog-a/ch02/run_skipped.va": (RUN + "`CHECK(1)\n// fake-run: skip\n", "accepted-unverified"),
    "verilog-a/ch02/run_crash.va": (RUN + "`CHECK(1)\n// fake-run: crash\n", "crash"),
    "verilog-a/ch02/run_hang.va": (RUN + "`CHECK(1)\n// fake-run: hang\n", "timeout"),
    "verilog-a/ch02/run_checks_exact.va": (RUN + "//! checks 2\n`CHECK(1)\n// fake-run: two\n", "pass"),
    "verilog-a/ch02/run_checks_short.va": (RUN + "//! checks 3\n`CHECK(1)\n// fake-run: two\n", "fail"),
    "verilog-a/ch02/run_exit_named.va": (RUN + "//! exit 1\n// fake-run: exit1\n", "pass"),
    "verilog-a/ch02/run_exit_unexpected.va": (RUN + "`CHECK(1)\n// fake-run: exit1\n", "fail"),
    "verilog-a/ch02/run_stdout_text.va": (RUN + "//! stdout got=1 want=1\n// fake-run: ok\n", "pass"),
    "verilog-a/ch02/run_stdout_missing.va": (RUN + "//! stdout no such text\n// fake-run: ok\n", "fail"),
    "verilog-a/ch02/run_backend_gap.va": (RUN + "`CHECK(1)\n// fake: emit-unimpl\n// fake-run: ok\n", "pass"),
    "verilog-a/ch02/reject_run_fails.va": ("//! reject-run fails at run time\n// fake-run: exit1\n", "pass"),
    # An illegal fixture the compiler accepts and the run refuses: only a twin that passes its own run ties that to the rule.
    "verilog-a/ch02/bad_run_refused_rejected.va": ("//! reject E1\n//! neighbour run_checks_exact.va\n// fake-run: exit1\n", "pass"),
    "verilog-a/ch02/bad_run_refused_weak_twin_rejected.va": ("//! reject E1\n//! neighbour ../ch01/legal_run.va\n// fake-run: exit1\n", "rejected-unverified"),
    "verilog/09_x/transcript_equal.v": ("module m; endmodule\n// fake-run: gold\n", "pass"),
    "verilog/09_x/transcript_equal.expected.txt": ("PASSED\n", None),
    "verilog/09_x/transcript_differs.v": ("module m; endmodule\n// fake-run: ok\n", "fail"),
    "verilog/09_x/transcript_differs.expected.txt": ("PASSED\n", None),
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
    "verilog-a/ch01/reject_run.va": ("//! reject-run fails at run time\n", "fail"),   # the run must fail, and it ran cleanly
    "verilog-a/ch01/reject_run_refused.va": ("//! reject-run fails at run time\n// fake: reject\n", "fail"),
    "verilog-a/ch01/helper.va": ("// a helper: no directive, so not a test\n// fake: crash\n", None),
    "verilog/09_x/transcript.v": ("// lang: verilog\nmodule m; endmodule\n// fake-run: skip\n", "accepted-unverified"),
    "verilog/09_x/transcript.expected.txt": ("PASSED\n", None),
    "verilog/09_x/two_files.v": ("//! inherited IEEE 1364-2005 12.1\n//@ files other.v\n//! stdout ok\n// fake: need2\n// fake-run: ok\n", "pass"),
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
# docs/conformance/reasons.tsv for the synthetic suite: (expect, twin) of the fixtures that no
# twin of the suite settles. The fake compiler reports VA0201 on line 1 in the mode `reject`.
MEND = '[[2, "fake: reject", "fake: accept"]]'
OURS = "//! reject E1\n// fake: reject\n"
REASONS = {
    "ours_right": ("VA0201@1", MEND, OURS, "pass"),
    "ours_wrong_code": ("VA0301@1", MEND, OURS, "rejected-unverified"),
    "ours_wrong_line": ("VA0201@2", MEND, OURS, "rejected-unverified"),
    "ours_second_error_missing": ("VA0201@1 VA0201@2", MEND, OURS, "rejected-unverified"),
    "ours_twin_refused": ("VA0201@1", '[[1, "E1", "E2"]]', OURS, "rejected-unverified"),
    "ours_edit_no_match": ("VA0201@1", '[[2, "no such text", ""]]', OURS, "rejected-unverified"),
    "ours_edit_twice": ("VA0201@1", '[[2, "e", ""]]', OURS, "rejected-unverified"),
    "ours_whole_line": ("VA0201@1", '[[2, null, ""]]', OURS, "pass"),
    "ours_twin_runs": ("VA0201@1", MEND, OURS + "`CHECK(1)\n// fake-run: ok\n", "pass"),
    "ours_twin_run_fails": ("VA0201@1", MEND, OURS + "`CHECK(1)\n// fake-run: ok0\n", "rejected-unverified"),
    "ours_accepted": ("VA0201@1", MEND, "//! reject E1\n// fake: accept\n", "fail"),
    "ours_has_a_twin": ("VA0301@1", MEND, OURS + "//! neighbour legal_run.va\n", "pass"),
}
SUITE.update({"verilog-a/ch01/%s.va" % k: (v[2], v[3]) for k, v in REASONS.items()})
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
        reasons = os.path.join(tmp, "reasons.tsv")
        with open(reasons, "w") as f:
            f.write("path\tclause\trule\texpect\ttwin\n")
            for k, v in REASONS.items():
                f.write("verilog-a/ch01/%s.va\tLRM 1.2\ta rule\t%s\t%s\n" % (k, v[0], v[1]))
        base = [sys.executable, os.path.join(HERE, "run.py"), "--vamsc", fake, "--suite", suite,
                "--reasons", reasons, "--timeout", "3", "--jobs", "4", "--quiet"]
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
                  ("back end gap" in got.get("verilog-a/ch02/run_backend_gap.va", {}).get("detail", ""), "a back-end gap is recorded beside a pass"),
                  ("2 ok= line(s)" in got.get("verilog-a/ch02/run_checks_exact.va", {}).get("detail", ""), "a pass names its evidence"),
                  ("ok=0" in got.get("verilog-a/ch02/run_ok0.va", {}).get("detail", ""), "a failed run says why"),
                  ("exit 77" in got.get("verilog-a/ch02/run_skipped.va", {}).get("detail", ""), "a skipped run is named"),
                  ("in the run" in got.get("verilog-a/ch02/run_crash.va", {}).get("detail", ""), "a crash in the run says so"),
                  (got.get("verilog-a/ch01/bad_notimpl_rejected.va", {}).get("detail", "").startswith("refused as not implemented"),
                   "a not-implemented refusal is named"),
                  (got.get("verilog-a/ch01/ours_right.va", {}).get("detail", "").startswith("reason checked by our table"),
                   "a pass by our table says so"),
                  (got.get("verilog-a/ch01/ours_has_a_twin.va", {}).get("detail", "") == "legal twin legal_run.va compiles",
                   "a twin of the suite goes before our table"),
                  (p.stdout.count("Of the passes, 3 are refusals") == 1, "passes by our table are counted apart")]
        for ok, what in checks:
            if not ok:
                bad += 1
                print("BAD  " + what)
        # Without the table those refusals are unverified; a malformed table is an error.
        p = subprocess.run(base + ["--no-reasons", "--filter", "ours_right", "--tsv", tsv + ".none"], stdout=subprocess.PIPE,
                           stderr=subprocess.PIPE, text=True)
        if [r["verdict"] for r in read_tsv(tsv + ".none")] != ["rejected-unverified"]:
            bad += 1
            print("BAD  --no-reasons")
        with open(reasons + ".bad", "w") as f:
            f.write("path\tclause\trule\texpect\ttwin\nx.va\tLRM 1\ta rule\tVA0201\t[]\n")
        p = subprocess.run(base + ["--reasons", reasons + ".bad"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if p.returncode == 0 or "bad row" not in p.stderr:
            bad += 1
            print("BAD  a malformed table of reasons was accepted")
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
