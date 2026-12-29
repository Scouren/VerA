#!/usr/bin/env python3
"""Run vamsc over the VAMS Conformance Suite and judge every fixture.

    tools/conformance/run.py --vamsc build/vamsc --suite <suite checkout>
                             [--filter SUBSTR] [--jobs N] [--tsv out.tsv]
                             [--compare old.tsv] [--timeout S] [--no-emit]

What a fixture expects is read exactly as the suite's own harness reads it
(harness/conform.c): the `//!` and `//@` lines of the source and the
`<stem>.expected.*` files beside it. vamsc is run as a compiler, and a legal
fixture that compiles is then executed with `vamsc --run` (the reference
runner) and its transcript judged as conform.c's judge_output judges it:

    pass                 the expectation is met AND that can be justified:
                         * a run fixture compiled, `vamsc --run` exited with
                           the status the fixture names (0 unless `//! exit`)
                           and its transcript holds what the fixture asks
                           for: no `ok=0`, at least one `ok=` where the
                           source has self-checks, exactly `//! checks N` of
                           them, every `//! stdout` text, the bytes of
                           `<stem>.expected.txt`;
                         * a `//! reject-run` fixture compiled and its run
                           ended with a diagnosed failure (exit 1..125);
                         * an accept-only fixture compiled, or
                         * a `//! reject` fixture was refused with a real
                           diagnostic while the legal twin it names with
                           `//! neighbour` compiled (so the refusal is caused
                           by what differs between the two). A fixture that
                           is only refused by its run needs a twin that
                           passes its own run.
    accepted-unverified  a run fixture compiled, but nothing was judged: the
                         runner said it cannot express the testbench (exit
                         77: a directive or a construct it lacks), or the
                         fixture gives nothing to judge but the exit status.
    rejected-unverified  a `//! reject` fixture was refused, but nothing shows
                         it was refused for the stated reason: it names no
                         legal twin, or vamsc refuses the twin too, or the
                         diagnostic says "not implemented".
                         docs/conformance/reasons.tsv (--reasons) settles most
                         of these: it says, for a fixture without a usable twin,
                         which rule the source breaks, with which code and on
                         which line vamsc must report it, and the smallest edit
                         that makes the source legal. The fixture counts as
                         `pass` when the refusal is that one AND vamsc accepts
                         the edited source (and it runs, where it has checks).
                         Such a pass is marked "reason checked by our table" and
                         counted apart: the twin is ours, not the suite's.
    fail                 legal input refused, illegal input accepted, or a
                         run that does not meet the fixture's expectation.
    crash                vamsc died on a signal, reported an internal
                         compiler error, or failed IR verification / code
                         generation (VA0901, VA0903).
    timeout              vamsc did not finish in --timeout seconds.
    unsupported          not an input vamsc takes: a VPI application (.c) or a
                         SPICE deck (.sp). Counted against the score, as the
                         suite counts a skip. With --vpi-apps a VPI
                         application is built with the system C compiler and
                         run in `vamsc --run --vpi=` (untrusted code: opt-in,
                         in a scratch directory, without a network), and
                         judged as a run fixture; a failed build is a fail.
                         With --via=exe the design is compiled with the application
                         into a program (`--emit=exe --vpi=`), which is run.

A Verilog fixture (tests/verilog) is not compiled through sema: `vamsc --run
--stop-after=elab` elaborates it (the compile step), and `vamsc --run` simulates
it; stdout is its transcript, `//! expect vcd OUT == GOLD` compares the dump the
run wrote after conform.c's normalisation (vcd_norm).

Only the Python standard library is used. The suite is read, never written;
vamsc runs in a scratch directory. Fixtures are never special-cased by name.
"""
import argparse
import collections
import concurrent.futures
import json
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading

# --------------------------------------------------------------------------
# The suite's rules (mirrors harness/conform.c; keep the two in step)
# --------------------------------------------------------------------------

SOURCE_EXT = (".va", ".vams", ".v", ".c", ".sp")

# Directives that only say what a test cites; any other `//!` keyword is a
# testbench the tool must run (conform.c: is_meta).
META = {"lrm", "inherited", "lrm-reject", "inherited-reject", "neighbour",
        "reject", "reject-only", "warn", "nowarn"}

# The `//@` lines conform.c knows. Only `files` has a vamsc equivalent.
AT_KNOWN = {"files", "libmap", "liblist", "std", "protect-keys", "negative-timing"}
# `//@` keys that become vamsc options (at_options); the others are reported unmapped.
AT_MAPPED = {"negative-timing", "libmap", "liblist", "std", "protect-keys"}


def at_options(path, home=None):
    """The vamsc options a fixture's `//@` lines ask for."""
    opts = []
    home = home or os.path.dirname(path)
    for line in (read_text(path) or "").split("\n"):
        at = directive(line, "//@")
        if at is None:
            continue
        parts = at.split()
        if parts and parts[0] == "negative-timing":
            opts.append("--negative-timing")
        elif parts and parts[0] == "libmap" and len(parts) > 1:
            opts.append("--libmap=" + os.path.join(home, parts[1]))
        elif parts and parts[0] == "liblist":
            opts += ["--liblist=" + lib for lib in parts[1:]]
        elif parts and parts[0] == "std" and len(parts) > 1:
            opts.append("--std=" + parts[1])
        elif parts and parts[0] == "protect-keys" and len(parts) > 1:
            # Clause 28: the fixture's public test keys and host profile (IV, padding).
            opts.append("--protect-keys=" + os.path.normpath(os.path.join(home, parts[1])))
    return opts


def std_options(path):
    """`//@ std`, for every language (the others are Verilog options)."""
    return [o for o in at_options(path) if o.startswith("--std=")]

# Suite language (the directory under tests/) -> vamsc's -x.  Annex E
# (tests/spice) is Verilog-AMS's SPICE compatibility and is judged in a
# Verilog-AMS compiler (the suite's tools/report.py: "spice": "verilog-ams").
XLANG = {"verilog": "verilog", "verilog-a": "verilog-a",
         "verilog-ams": "verilog-ams", "spice": "verilog-ams"}

# The category a fixture's score is reported under, as the suite's own
# tools/report.py files it: by the directory under tests/, Annex E
# (tests/spice) with Verilog-AMS, and a SPICE deck under SPICE wherever it is.
CATEGORY = {"verilog": "Verilog", "verilog-a": "Verilog-A", "verilog-ams": "Verilog-AMS",
            "spice": "Verilog-AMS", "netlist": "SPICE"}


def category_of(name):
    if name.endswith(".sp"):
        return "SPICE"
    top = name.split("/", 1)[0]
    return CATEGORY.get(top, top)


CLAUSE = re.compile(r"^(?:[0-9]+|[A-H])(?:\.[0-9]+)*(?::[0-9]+)?$")


def directive(line, marker):
    """The body of a line that, trimmed on the left, starts with `marker`."""
    s = line.lstrip(" \t")
    if not s.startswith(marker):
        return None
    return s[len(marker):].lstrip(" \t").rstrip("\r\n \t")


class Spec:
    """What one fixture expects (conform.c: parse)."""

    def __init__(self):
        self.reject = False
        self.reject_run = False
        self.needs_run = False
        self.run_why = ""          # the first thing that makes it a run test
        self.clauses = []          # "lrm:4.5.7:2", "1364:9.7.4"
        self.neighbours = []       # paths relative to the fixture
        self.reject_notes = []
        self.files = []            # `//@ files`, relative to the fixture
        self.unmapped = []         # `//@` keys vamsc has no option for
        self.bad = ""              # a directive the harness itself would refuse
        # What the run must produce (conform.c: Spec, judge_output).
        self.self_checks = False   # the source has `CHECK macros or `ok=` text
        self.exit_want = None      # None: 0 (1..125 for reject-run); "any"; or an int
        self.checks_want = -1      # `//! checks N`
        self.stdout_want = []      # `//! stdout TEXT`
        self.diagnostic = False    # `//! diagnostic`
        self.gold = ""             # <stem>.expected.txt or `//! expect stdout F`
        self.errgold = ""          # <stem>.expected.stderr.txt
        self.vcd = None            # (output file, gold file) of `//! expect vcd`
        self.path = ""             # the fixture itself


def read_text(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace", newline="") as f:
            return f.read()
    except OSError:
        return None


def sibling(path, suffix):
    return os.path.splitext(path)[0] + suffix


def is_test(path):
    """conform.c: is_test."""
    if os.path.exists(sibling(path, ".expected.txt")) or os.path.exists(sibling(path, ".expected.json")):
        return True
    text = read_text(path)
    if text is None:
        return False
    for line in text.split("\n"):
        d = directive(line, "//!")
        if d:
            if not path.endswith(".c"):
                return True
            if (d + " ").startswith("design ") and d != "design":
                return True
    return False


def parse_spec(path):
    """conform.c: parse, plus the citations tools/coverage.py reads."""
    sp = Spec()
    sp.path = path
    text = read_text(path) or ""
    self_checks = sp.self_checks = "`CHECK" in text or "ok=" in text
    named_gold = ""
    for line in text.split("\n"):
        at = directive(line, "//@")
        if at is not None:
            parts = at.split(None, 1)
            kw = parts[0] if parts else ""
            rest = parts[1] if len(parts) > 1 else ""
            if kw == "files":
                sp.files += rest.split()
            elif kw in AT_MAPPED:
                pass
            elif kw in AT_KNOWN:
                sp.unmapped.append(kw)
            else:
                sp.bad = "unknown directive //@ " + kw
            continue
        d = directive(line, "//!")
        if not d:
            continue
        parts = d.split(None, 1)
        kw = parts[0]
        arg = parts[1] if len(parts) > 1 else ""
        if kw in ("reject", "reject-only"):
            sp.reject = True
            if arg:
                sp.reject_notes.append(arg)
        elif kw == "reject-run":
            sp.reject_run = True
        elif kw == "neighbour" and arg:
            sp.neighbours.append(arg.split()[0])
        elif kw == "exit":
            a = arg.strip()
            if a[:3] == "any" and not a[3:].strip():
                sp.exit_want = "any"
            elif a.isdigit() and int(a) <= 125:
                sp.exit_want = int(a)
            else:
                sp.bad = "//! exit takes 0..125 or `any`: " + arg
        elif kw == "checks":
            m = re.match(r"\s*([0-9]+)", arg)
            sp.checks_want = int(m.group(1)) if m else 0
        elif kw == "diagnostic":
            sp.diagnostic = True
        elif kw == "stdout" and len(sp.stdout_want) < 16:
            sp.stdout_want.append(arg.strip())
        elif kw == "expect":
            m = re.match(r"stdout\s+(\S+)", arg)
            v = re.match(r"vcd\s+(\S+)\s+==\s+(\S+)", arg)
            if m:
                named_gold = m.group(1)
            elif v:
                sp.vcd = (v.group(1), v.group(2))
            else:
                sp.bad = "bad //! expect: " + arg
        if kw in ("lrm", "inherited", "lrm-reject", "inherited-reject"):
            std = "lrm" if kw.startswith("lrm") else "1364"
            body = arg.replace("IEEE 1364-2005", " ").replace("annex ", "")
            for tok in re.split(r"[\s,]+", body):
                if CLAUSE.match(tok) and (std + ":" + tok) not in sp.clauses:
                    sp.clauses.append(std + ":" + tok)
        if kw not in META and not sp.needs_run:
            sp.needs_run, sp.run_why = True, "//! " + kw
    if named_gold:
        sp.gold = os.path.join(os.path.dirname(path), named_gold)
        if not os.path.exists(sp.gold):
            sp.bad = "//! expect stdout %s: no such file" % named_gold
    elif os.path.exists(sibling(path, ".expected.txt")):
        sp.gold = sibling(path, ".expected.txt")
    if os.path.exists(sibling(path, ".expected.stderr.txt")):
        sp.errgold = sibling(path, ".expected.stderr.txt")
    if not sp.needs_run:
        if os.path.exists(sibling(path, ".expected.txt")):
            sp.needs_run, sp.run_why = True, "expected.txt"
        elif self_checks:
            sp.needs_run, sp.run_why = True, "self-checks"
        elif path.endswith(".c"):
            sp.needs_run, sp.run_why = True, "vpi application"
        elif os.path.exists(sibling(path, ".expected.json")):
            sp.needs_run, sp.run_why = True, "expected.json"
    return sp


def expected_of(sp):
    if sp.reject:
        return "reject"
    if sp.reject_run:
        return "reject-run"
    return "run" if sp.needs_run else "accept"


def vpi_application_of(path):
    """conform.c: app_of. A design whose same-stem `.c` names it with
    `//! design` is that VPI application's input and runs as the `.c`."""
    if path.endswith(".c"):
        return None
    c = sibling(path, ".c")
    text = read_text(c)
    if text is None:
        return None
    want = os.path.basename(path)
    for line in text.split("\n"):
        d = directive(line, "//! design")
        if d is not None and d == want:
            return c
    return None


def discover(tests_root):
    """Every fixture under <suite>/tests, as conform finds them:
    [(name, abspath, language)], sorted by name. The name is the path from
    tests/, which is how conform prints a test and how an xfail file lists it."""
    out = []
    for dirpath, dirnames, filenames in os.walk(tests_root):
        dirnames.sort()
        for fn in sorted(filenames):
            path = os.path.join(dirpath, fn)
            if "/include/" in path or not fn.endswith(SOURCE_EXT) or not is_test(path):
                continue
            name = os.path.relpath(path, tests_root)
            if os.sep not in name:
                continue
            lang = name.split(os.sep, 1)[0]
            if fn.endswith(".c") or vpi_application_of(path):
                lang = "vpi"
            elif fn.endswith(".sp"):
                lang = "netlist"
            out.append((name.replace(os.sep, "/"), path, lang))
    out.sort()
    return out


# --------------------------------------------------------------------------
# Running vamsc
# --------------------------------------------------------------------------

# Diagnostics that say "the compiler lacks this", never "your source is wrong".
UNIMPLEMENTED_CODES = {"VA0902", "VA0800"}   # VA0800: the digital simulator lacks this
# Internal errors: the compiler found a bug in itself.
INTERNAL_CODES = {"VA0901", "VA0903"}
# The driver could not read its input: says nothing about the source.
DRIVER_CODES = {"VA1001", "VA0105"}
ICE_TEXT = "internal compiler error"


# The reference runner's "this testbench cannot be expressed" (conform.c: status 77 is SKIP).
RUN_SKIP = 77
# The languages whose run prints its transcript on one stream (the suite's
# tools/vera.conf merges stderr into stdout for them; a Verilog design keeps
# the two apart, and `.expected.txt` is its stdout alone).
MERGED_STREAMS = {"verilog-a", "verilog-ams", "spice"}


class RunOutcome:
    """One `vamsc --run`."""
    __slots__ = ("status", "out", "err", "sig", "argv", "vcd_text", "na")

    def __init__(self, status, out, err, argv):
        self.status = status       # exit code, negative signal number, or "timeout"
        self.out = out
        self.err = err
        self.argv = argv
        self.sig = ""
        self.vcd_text = None       # the `//! expect vcd` output file the run wrote
        self.na = None             # --via=lib|osdi: why the fixture had no library route
        if isinstance(status, int) and status < 0:
            try:
                self.sig = signal.Signals(-status).name
            except ValueError:
                self.sig = "SIG%d" % -status

    def crashed(self):
        return (isinstance(self.status, int) and (self.status < 0 or (self.status >= 126)
                or (self.status == 70))) or ICE_TEXT in self.out or ICE_TEXT in self.err


def count(hay, needle):
    """conform.c: count (non-overlapping occurrences)."""
    return hay.count(needle)


def foreign_line(text, sp):
    """conform.c: foreign_line. A non-blank line that holds no `//! stdout`
    text: one the tool printed, not the test."""
    for line in text.split("\n"):
        if not line.strip(" \t\r"):
            continue
        if not any(w in line for w in sp.stdout_want):
            return True
    return False


def judge_run(sp, ro, work):
    """conform.c: the run half of run_test, and judge_output. Returns
    (met, why, evidence): `met` says the run is what the fixture expects,
    `why` names the first expectation that is not met, and `evidence` lists
    what was actually judged (an exit status of 0 alone is not evidence)."""
    status, out, err = ro.status, ro.out, ro.err
    evidence = []
    if sp.reject or sp.reject_run:
        ok = status == sp.exit_want if isinstance(sp.exit_want, int) and sp.exit_want > 0 else 1 <= status <= 125
        if not ok:
            return False, ("ran cleanly; expected a rejection" if status == 0 else "run exited %d" % status), evidence
        evidence.append("the run failed with exit %d" % status)
    else:
        want = 0 if sp.exit_want is None else sp.exit_want
        if (want == "any" and not 0 <= status <= 125) or (want != "any" and status != want):
            head = (err or out).split("\n", 1)[0][:200]
            return False, "run exited %d%s" % (status, ": " + head if head else ""), evidence
        if want != "any" and want != 0:
            evidence.append("exit status %d" % status)
    if sp.gold:
        want_text = read_text(sp.gold)
        if want_text is None or want_text != out:
            return False, "stdout differs from %s" % os.path.basename(sp.gold), evidence
        evidence.append("transcript equals %s" % os.path.basename(sp.gold))
    if sp.errgold:
        want_text = read_text(sp.errgold)
        if want_text is not None:
            if want_text not in err:
                return False, "stderr lacks %s" % os.path.basename(sp.errgold), evidence
            evidence.append("stderr holds %s" % os.path.basename(sp.errgold))
    if sp.diagnostic:
        if not foreign_line(out, sp) and not foreign_line(err, sp):
            return False, "no diagnostic: the run printed only the test's own lines", evidence
        evidence.append("a diagnostic was printed")
    for w in sp.stdout_want:
        if w not in out:
            return False, "stdout lacks \"%s\"" % w, evidence
        evidence.append("stdout has \"%s\"" % w)
    bad, total = count(out, "ok=0"), count(out, "ok=")
    if bad:
        return False, "%d of %d assertion(s) reported ok=0" % (bad, total), evidence
    if sp.checks_want >= 0 and total != sp.checks_want:
        return False, "expected exactly %d ok= line(s), got %d" % (sp.checks_want, total), evidence
    if sp.self_checks and total == 0 and not sp.reject and not sp.reject_run:
        return False, "no assertion printed an ok= line", evidence
    if total:
        evidence.append("%d ok= line(s), all ok=1" % total)
    if sp.vcd:
        gold = read_text(os.path.join(os.path.dirname(sp.path), sp.vcd[1])) if sp.path else None
        got = getattr(ro, "vcd_text", None)
        if gold is None:
            return False, "`//! expect vcd`: no gold file %s" % sp.vcd[1], evidence
        if got is None:
            return False, "the run wrote no %s" % sp.vcd[0], evidence
        a, b = vcd_norm(got), vcd_norm(gold)
        if a is None or b is None or a != b:
            return False, "%s differs from %s after normalisation" % (sp.vcd[0], sp.vcd[1]), evidence
        evidence.append("%s equals %s (normalised as conform.c does)" % (sp.vcd[0], sp.vcd[1]))
    return True, "", evidence


def vcd_norm(text):
    """A VCD as lines with every choice IEEE 1364-2005 18.2 leaves to the
    writer made one way (conform.c: vcd_norm). None if the header is
    malformed."""
    tok = text.split()
    n = len(tok)
    vcd = "$enddefinitions" in tok

    def past_end(i):
        while i < n and tok[i] != "$end":
            i += 1
        return i + (1 if i < n else 0)

    out, g = [], []
    code_names = {}      # identifier code -> [hierarchical names]
    is_event = {}
    path, up = "", []
    header = vcd

    def flush_sorted():
        g.sort()
        out.extend(g)
        del g[:]

    def names_of(code):
        return code_names.get(code, [code])

    i = 0
    while i < n:
        t = tok[i]
        if t in ("$date", "$version", "$comment"):
            i = past_end(i)
        elif not vcd:
            out.append(t)
            i += 1
        elif header and t == "$timescale":
            e = past_end(i)
            g.append("$timescale " + "".join(tok[i + 1:e - 1]))
            i = e
        elif header and t == "$scope":
            if i + 2 >= n:
                return None
            up.append(len(path))
            path = path + ("." if path else "") + tok[i + 2]
            g.append("$scope %s %s" % (path, tok[i + 1]))
            i = past_end(i)
        elif header and t == "$upscope":
            if not up:
                return None
            path = path[:up.pop()]
            i = past_end(i)
        elif header and t == "$var":
            e = past_end(i)
            if e < i + 6:
                return None
            ref = "".join(tok[i + 4:e - 1])
            br = ref.find("[")
            if br >= 0 and ":" in ref[br:] and tok[i + 1] in ("integer", "time"):
                ref = ref[:br]
            name = path + ("." if path else "") + ref
            code_names.setdefault(tok[i + 3], []).append(name)
            is_event[tok[i + 3]] = tok[i + 1] == "event"
            g.append("$var %s %s %s" % (tok[i + 1], tok[i + 2], name))
            i = e
        elif header and t == "$enddefinitions":
            flush_sorted()
            kept = []
            for line in out:
                if not kept or kept[-1] != line:
                    kept.append(line)
            out[:] = kept
            header = False
            i = past_end(i)
        elif header:
            g.append(t)
            i += 1
        elif t[0] in "#$":
            # A time or a section keyword: the changes gathered so far are one
            # unordered set. A section with no change and a time that heads
            # none are dropped.
            if g:
                flush_sorted()
            if t == "$end":
                i += 1
                continue
            # Keep the marker only if a change follows before the next marker.
            j = i + 1
            while j < n and tok[j] == "$end":
                j += 1
            if j < n and tok[j][0] not in "#$":
                out.append(t)
            i += 1
        else:
            # A value change: scalar `1!`, vector `b1010 !`, real `r1.5 !`.
            c = t[0]
            if c in "bBrR":
                if i + 1 >= n:
                    return None
                value, code = t.lower(), tok[i + 1]
                i += 2
            else:
                value, code = t[0].lower(), t[1:]
                i += 1
            for name in names_of(code):
                g.append("%s %s" % ("1" if is_event.get(code) else value, name))
    flush_sorted()
    return "\n".join(out)


class Outcome:
    __slots__ = ("kind", "rc", "sig", "errors", "nwarn", "stderr_head", "argv", "emit", "emit_note")

    def __init__(self):
        self.kind = ""         # accepted | rejected | crash | timeout
        self.rc = None
        self.sig = ""
        self.errors = []       # dicts: code, stage, message, file, line, column, macro
        self.nwarn = 0
        self.stderr_head = ""
        self.argv = []
        self.emit = ""         # "", "ok", "nothing", "unimplemented" or "failed"
        self.emit_note = ""    # what the back end said it lacks


class Runner:
    def __init__(self, vamsc, stdlib, tests_root, timeout, mem_mib, emit, scratch, via="run"):
        self.via = via
        self.vamsc = vamsc
        self.stdlib = stdlib
        self.tests_root = tests_root
        self.include = os.path.join(tests_root, "include")
        self.timeout = timeout
        self.mem_kib = mem_mib * 1024
        self.emit = emit
        self.scratch = scratch
        self.memo = {}
        self.run_memo = {}
        self.na = {}               # --via=lib|osdi: path -> why the fixture had no library route
        self.lock = threading.Lock()
        self.counter = 0
        self.env = dict(os.environ, NO_COLOR="1", LC_ALL="C")
        self.cc = os.environ.get("CC", "cc")
        self.vpi_include = os.path.join(os.path.dirname(os.path.abspath(vamsc)), "..", "include", "vams", "vpi")
        self.isolate = []          # --vpi-apps: ["unshare", "-n", "--"] (no network for the applications)
        self.vpi_log = None        # --vpi-log: a directory for each application's full output

    def base_argv(self, path, lang, files, home=None):
        """`home`: the directory the names in the source refer to (its own, unless
        the source is an edited copy of a fixture)."""
        d = home or os.path.dirname(path)
        ats = at_options(path, d)
        if lang == "verilog":
            # A Verilog design is elaborated by `vamsc --run` (src/run/digital_*), not by
            # sema: --stop-after=elab runs every compile-time check and simulates nothing.
            return ([self.vamsc, "-Werror=lrm", "-x", "verilog", "-I", self.include, "-I", d,
                     "--error-format=json", "--color=never", "-j", "1", "--run", "--stop-after=elab"] + ats + [path]
                    + [os.path.join(d, f) for f in files])
        if std_options(path):   # an IEEE 1364 standard: the design is Verilog, run as one
            return ([self.vamsc, "-Werror=lrm", "-x", XLANG[lang], "-I", self.include, "-I", d,
                     "--error-format=json", "--color=never", "-j", "1", "--run", "--stop-after=elab"] + std_options(path) + [path]
                    + [os.path.join(d, f) for f in files])
        return ([self.vamsc, "-Werror=lrm", "-x", XLANG[lang], "-I", self.include, "-I", d, "-I", self.stdlib,
                 "--error-format=json", "--color=never", "--verify-each", "-j", "1", path]
                + [os.path.join(d, f) for f in files])

    def spawn(self, argv, cwd, merge=False):
        """Run one command under a timeout, an address-space limit and no
        core dump. Returns (status, stdout, stderr); status is the exit code,
        a negative signal number, or the string "timeout". With `merge`,
        stderr goes into stdout (the shell's `2>&1`)."""
        sh = "ulimit -c 0; ulimit -v %d; exec \"$@\"" % self.mem_kib
        p = subprocess.Popen(["/bin/sh", "-c", sh, "sh"] + argv, cwd=cwd, env=self.env,
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT if merge else subprocess.PIPE,
                             start_new_session=True)
        try:
            out, err = p.communicate(timeout=self.timeout)
            status = p.returncode
        except subprocess.TimeoutExpired:
            try:
                os.killpg(p.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            out, err = p.communicate()
            status = "timeout"
        return status, out.decode("utf-8", "replace"), (err or b"").decode("utf-8", "replace")

    def classify(self, status, err, argv):
        o = Outcome()
        o.argv = argv
        plain = []
        for line in err.split("\n"):
            s = line.strip()
            if not s:
                continue
            d = None
            if s.startswith("{"):
                try:
                    d = json.loads(s)
                except ValueError:
                    d = None
            if not isinstance(d, dict) or "code" not in d:
                plain.append(s)
                continue
            sev = d.get("severity", "")
            if sev in ("error", "fatal"):
                span = next((x for x in d.get("spans", []) if x.get("primary")), None) or {}
                exp = d.get("expansion") or []
                o.errors.append({"code": d.get("code", ""), "stage": d.get("stage", ""),
                                 "severity": sev, "message": d.get("message", ""),
                                 "file": span.get("file", ""), "line": span.get("line", 0),
                                 "column": span.get("column", 0),
                                 "macro": exp[0].get("macro", "") if exp else "",
                                 "use": exp[-1].get("line", 0) if exp else 0})   # the macro call in the source
            elif sev == "warning":
                o.nwarn += 1
        o.stderr_head = plain[0] if plain else ""
        if plain and ICE_TEXT in plain[0] and len(plain) > 1:
            # "at <file>:<line> in <function>": keep it, without the build machine's directories
            o.stderr_head += " " + re.sub(r"\S*/((?:src|include|tools|runtime)/\S+)", r"\1", plain[1])
        if status == "timeout":
            o.kind = "timeout"
            return o
        o.rc = status
        ice = ICE_TEXT in err
        internal = any(e["code"] in INTERNAL_CODES for e in o.errors)
        if status < 0:
            o.kind = "crash"
            try:
                o.sig = signal.Signals(-status).name
            except ValueError:
                o.sig = "SIG%d" % -status
        elif ice or internal or status >= 126:
            o.kind = "crash"
            o.sig = "ICE" if ice else ("internal-error" if internal else "exit-%d" % status)
        elif status == 0:
            o.kind = "accepted"
        else:
            o.kind = "rejected"
        return o

    def compile(self, path, lang, files=(), home=None):
        """The outcome of compiling one source (memoised: a legal twin is
        often a fixture of its own)."""
        key = (path, lang, tuple(files))
        with self.lock:
            if key in self.memo:
                return self.memo[key]
            self.counter += 1
            work = os.path.join(self.scratch, str(self.counter))
        os.makedirs(work, exist_ok=True)
        argv = self.base_argv(path, lang, files, home)
        status, _, err = self.spawn(argv, work)
        o = self.classify(status, err, argv)
        if o.kind == "accepted" and self.emit and lang != "verilog" and not std_options(path):
            # The check above stops before code generation. Legal input must
            # also get through the back end, so build a library from it.
            eargv = argv + ["--emit=lib", "-O0", "-o", os.path.join(work, "libfixture.a")]
            estatus, _, eerr = self.spawn(eargv, work)
            e = self.classify(estatus, eerr, eargv)
            if e.kind == "accepted":
                o.emit = "ok"
            elif e.kind == "rejected" and e.errors and all(x["code"] == "VA0904" for x in e.errors):
                o.emit = "nothing"      # no contributions and no processes: nothing to generate
            elif e.kind == "rejected" and e.errors and all(x["code"] == "VA0902" for x in e.errors):
                # The check-only run above got through lowering, so a "not
                # implemented" that only this run reports comes from the back end:
                # it names a construct its kernels lack. The source is legal and the
                # front end accepted it; the gap is recorded beside the verdict,
                # which the reference run decides.
                o.emit = "unimplemented"
                o.emit_note = e.errors[0]["message"]
            else:
                e.emit = "failed"
                o = e
        shutil.rmtree(work, ignore_errors=True)
        with self.lock:
            self.memo[key] = o
        return o

    def run(self, path, lang, files=(), vcd_out=None, home=None):
        """`vamsc --run` on one source, in a scratch directory that holds
        links to the data files the source names (conform.c: link_inputs)."""
        key = (path, lang, tuple(files))
        with self.lock:
            if key in self.run_memo:
                return self.run_memo[key]
            self.counter += 1
            work = os.path.join(self.scratch, str(self.counter))
        os.makedirs(work, exist_ok=True)
        d = home or os.path.dirname(path)
        text = read_text(path) or ""
        for word in set(re.findall(r"[A-Za-z0-9_.+-]+", text)):
            if "." in word and word not in (".", "..") and len(word) < 256:
                src = os.path.join(d, word)
                if os.path.isfile(src):
                    try:
                        os.symlink(src, os.path.join(work, word))
                    except OSError:
                        pass
        # --error-format=short where stderr joins the output: a warning quotes no source, whose
        # text (`ok=`) is not output of the run
        argv = ([self.vamsc, "-Werror=lrm", "-x", XLANG[lang], "-I", self.include, "-I", d, "-I", self.stdlib,
                 "--color=never", "-j", "1", "--run"] + (["--error-format=short"] if lang in MERGED_STREAMS else []) + (at_options(path, d) if lang == "verilog" else std_options(path)) + [path]
                + [os.path.join(d, f) for f in files])
        na = None
        if self.via in ("exe", "lib", "osdi"):
            # --via=exe: the same testbench through machine code. `vamsc --emit=exe` of a
            # source with `//!` lines builds a program that runs it (runtime/vams_tb.cpp) and
            # prints what --run prints; a Verilog design becomes a program that runs it
            # (runtime/vams_dig.h). It is judged exactly as the --run transcript is. A
            # source the back end cannot compile is judged by the build's own output.
            # --via=lib / --via=osdi: the program runs its testbench through a library built
            # from the same source (`--emit=shared` / `--emit=osdi` with --testbench-device),
            # loaded with dlopen and driven through the device contract / OSDI 0.4
            # (`./model --device=...`, runtime/vams_tb_lib.cpp). A split Verilog-AMS design
            # through the contract library: its analog half through the contract, its digital
            # half the library's (vams_library_mixed), or, without analog modules, the
            # library's digital model (vams_digital). A Verilog design, and a split design
            # through OSDI (analog only), have no such route: they run as --via=exe and are noted.
            model = os.path.join(work, "model")
            at = argv.index("--run")
            build = argv[:at] + ["--emit=exe", "-o", model] + argv[at + 1:]
            status, out, err = self.spawn(build, work, merge=lang in MERGED_STREAMS)
            run_argv = [model]
            if status == 0 and self.via != "exe":
                if lang == "verilog":
                    na = "a Verilog design: no library route"
                else:
                    lib = os.path.join(work, "libmodel.so" if self.via == "lib" else "model.osdi")
                    lbuild = argv[:at] + ["--emit=shared" if self.via == "lib" else "--emit=osdi", "--testbench-device", "-o", lib] + argv[at + 1:]
                    lstatus, lout, lerr = self.spawn(lbuild, work, merge=lang in MERGED_STREAMS)
                    if lstatus == 0:
                        run_argv = [model, "--device=%s:%s" % (self.via, lib)]
                    elif "the digital half of a mixed-signal design" in (lout or "") + (lerr or ""):
                        na = "a split mixed-signal design: no OSDI route"
                    elif "a Verilog-AMS design without analog modules" in (lout or "") + (lerr or ""):
                        na = "a design without analog modules: no OSDI route"
                    else:
                        status, out, err, build = lstatus, lout, lerr, lbuild
            if status == 0:
                argv = run_argv
                status, out, err = self.spawn(argv, work, merge=lang in MERGED_STREAMS)
                said = (out or "") + (err or "")
                if len(argv) > 1 and ("has no OSDI route" in said or "a Verilog design through a library device" in said):
                    na = "a split mixed-signal design: no OSDI route" if "has no OSDI route" in said else "a Verilog design: no library route"
                    argv = [model]
                    status, out, err = self.spawn(argv, work, merge=lang in MERGED_STREAMS)
            else:
                argv = build
        else:
            status, out, err = self.spawn(argv, work, merge=lang in MERGED_STREAMS)
        ro = RunOutcome(status, out, err, argv)
        ro.na = na
        if na:
            with self.lock:
                self.na[path] = na
        if vcd_out:
            # Read through a link only if the run replaced it: a file the suite
            # ships under that name is not what the run wrote.
            p = os.path.join(work, vcd_out)
            if os.path.isfile(p) and not os.path.islink(p):
                ro.vcd_text = read_text(p)
        shutil.rmtree(work, ignore_errors=True)
        with self.lock:
            self.run_memo[key] = ro
        return ro

    def link_inputs(self, work, sources):
        """Links in `work` to the data files the sources name (conform.c: link_inputs)."""
        for path in sources:
            d = os.path.dirname(path)
            for word in set(re.findall(r"[A-Za-z0-9_.+-]+", read_text(path) or "")):
                if "." in word and word not in (".", "..") and len(word) < 256:
                    src = os.path.join(d, word)
                    dst = os.path.join(work, word)
                    if os.path.isfile(src) and not os.path.lexists(dst):
                        try:
                            os.symlink(src, dst)
                        except OSError:
                            pass

    def run_vpi(self, cpath):
        """A VPI application of the suite (opt-in: --vpi-apps). The `.c` is
        untrusted code: it is built with the system C compiler into a shared
        object and loaded into `vamsc --run`, or with --via=exe into the
        program compiled from the design (docs/notes/digital-vpi.md,
        "Running the suite's VPI applications"); both steps run in a scratch
        directory of their own, under the timeout and address-space limit of
        every other run, without a network (unshare -n). Returns
        (RunOutcome or None, why): None with `why` when it could not be run."""
        with self.lock:
            if ("vpi", cpath) in self.run_memo:
                return self.run_memo[("vpi", cpath)]
            self.counter += 1
            work = os.path.join(self.scratch, "vpi%d" % self.counter)
        os.makedirs(work, exist_ok=True)
        result = self._run_vpi(cpath, work)
        shutil.rmtree(work, ignore_errors=True)
        with self.lock:
            self.run_memo[("vpi", cpath)] = result
        return result

    def _run_vpi(self, cpath, work):
        cdir = os.path.dirname(cpath)
        stem = os.path.splitext(os.path.basename(cpath))[0]
        design = None
        for line in (read_text(cpath) or "").split("\n"):
            d = directive(line, "//! design")
            if d:
                design = os.path.normpath(os.path.join(cdir, d.strip()))
                break
        if design is None or not os.path.isfile(design):
            return None, "no `//! design` file"
        so = os.path.join(work, stem + ".so")
        build = self.isolate + [self.cc, "-std=c99", "-shared", "-fPIC", "-I", self.vpi_include, "-I", cdir,
                                cpath, "-o", so]
        status, out, err = self.spawn(build, work)
        if status != 0 or not os.path.isfile(so):
            head = next((l for l in (err + out).split("\n") if "error" in l), (err or out).strip().split("\n")[0] if (err or out).strip() else "")
            return None, "build failed (%s): %s" % (status, head[:200])
        self.link_inputs(work, [cpath, design])
        ddir = os.path.dirname(design)
        if design.endswith(".v"):
            argv = ([self.vamsc, "-Werror=lrm", "-x", "verilog", "-I", self.include, "-I", ddir, "-I", cdir, "--color=never", "-j", "1",
                     "--run", "--vpi=" + so] + at_options(design) + at_options(cpath) + [design])
        else:
            # The language of the suite directory the design is in (tests/<language>/...), as
            # for any fixture; a `.va` outside tests/verilog-ams is Verilog-A.
            top = os.path.relpath(design, self.tests_root).split(os.sep, 1)[0]
            lang = "verilog-ams" if top == "verilog-ams" or design.endswith(".vams") else "verilog-a"
            argv = ([self.vamsc, "-Werror=lrm", "-x", lang, "-I", self.include, "-I", ddir, "-I", cdir, "-I", self.stdlib,
                     "--color=never", "-j", "1", "--run", "--vpi=" + so, "--vpi-testbench=" + cpath]
                    + std_options(design) + std_options(cpath) + [design])
        if self.via == "exe":   # a program that loads the application itself; keys are not in it
            program = os.path.join(work, "program")
            build = [a if a != "--run" else "--emit=exe" for a in argv]
            status, out, err = self.spawn(self.isolate + build + ["-o", program], work)
            argv = [program] + [a for a in argv if a.startswith("--protect-")] if status == 0 else build
        if self.via != "exe" or status == 0:
            status, out, err = self.spawn(self.isolate + argv, work)
        if self.vpi_log:
            with open(os.path.join(self.vpi_log, stem + ".log"), "w") as f:
                f.write("argv: %s\nstatus: %s\n--- stdout ---\n%s\n--- stderr ---\n%s" % (" ".join(argv), status, out, err))
        return RunOutcome(status, out, err, argv), ""


# --------------------------------------------------------------------------
# From a diagnostic to the language feature it stands for
# --------------------------------------------------------------------------

# Reserved words of the Verilog-AMS LRM 2023 (Annex B), which include those
# of IEEE 1364-2005. Used only to keep keywords and drop user identifiers when
# diagnostics are grouped; it never influences a verdict.
KEYWORDS = set("""
above abs absdelay absdelta abstol access acos acosh ac_stim aliasparam always analog analysis and asin
asinh assert assign atan atan2 atanh automatic begin branch buf bufif0 bufif1 case casex casez ceil cell
cmos config connect connectmodule connectrules continuous cos cosh cross ddt ddt_nature ddx deassign default
defparam design disable discipline discrete domain driver_update edge else end endcase endconfig
endconnectrules enddiscipline endfunction endgenerate endmodule endnature endparamset endprimitive endspecify
endtable endtask event exclude exp expm1 final_step flicker_noise floor flow for force forever fork from
function generate genvar ground highz0 highz1 hypot idt idtmod idt_nature if ifnone incdir include inf initial
initial_step inout input instance integer join laplace_nd laplace_np laplace_zd laplace_zp large last_crossing
liblist library limexp ln ln1p localparam log macromodule max medium merged min module nand nature negedge
net_resolution nmos noise_table noise_table_log nor noshowcancelled not notif0 notif1 or output parameter
paramset pmos posedge potential pow primitive pull0 pull1 pulldown pullup pulsestyle_onevent
pulsestyle_ondetect rcmos real realtime reg release repeat resolveto rnmos rpmos rtran rtranif0 rtranif1
scalared sin sinh showcancelled signed slew small specify specparam split sqrt string strong0 strong1 supply0
supply1 table tan tanh task time timer tran tranif0 tranif1 transition tri tri0 tri1 triand trior trireg
units unsigned use uwire vectored wait wand weak0 weak1 while white_noise wire wor wreal xnor xor zi_nd zi_np
zi_zd zi_zp
""".split())

TICKED = re.compile(r"`([^`]*)`")
WORD = re.compile(r"[A-Za-z_][A-Za-z0-9_$]*")
SYSNAME = re.compile(r"\$[A-Za-z_][A-Za-z0-9_$]*")
NUMBER = re.compile(r"^[0-9][0-9A-Za-z_.'+-]*$")
FIRST_TOKEN = re.compile(r"\s*(\$?[A-Za-z_][A-Za-z0-9_$]*|`[A-Za-z_][A-Za-z0-9_]*|[0-9]+|\S)")

_lines = {}
_lines_lock = threading.Lock()


def source_line(path, line):
    with _lines_lock:
        if path not in _lines:
            text = read_text(path)
            _lines[path] = text.split("\n") if text is not None else []
        ls = _lines[path]
    return ls[line - 1] if 0 < line <= len(ls) else ""


# Names the standard headers define (Annex D): a diagnostic that names one is
# about the standard definitions, not about a user identifier.
STANDARD_NAMES = set("""
electrical voltage current magnetic thermal kinematic kinematic_v rotational rotational_omega logic ddiscrete
Voltage Current Charge Flux Magneto_Motive_Force Temperature Power Position Velocity Acceleration Impulse Force
Angle Angular_Velocity Angular_Acceleration Angular_Force
""".split())
# Compiler directives of IEEE 1364-2005 clause 19 and LRM clause 10.
DIRECTIVES = set("""
begin_keywords celldefine default_discipline default_nettype default_transition define else elsif end_keywords
endcelldefine endif ifdef ifndef include line nounconnected_drive pragma resetall timescale unconnected_drive
undef __FILE__ __LINE__ __VAMS_ENABLE__ __VAMS_COMPACT_MODELING__
""".split())
STANDARD_MACRO = re.compile(r"^[MP]_[A-Z0-9_]+$")     # constants.vams


def generalise(tok):
    """A token as it should appear in a group name: keywords, system names,
    standard names and punctuation stay; user identifiers and literals become
    placeholders."""
    if not tok:
        return tok
    if tok in KEYWORDS or tok in STANDARD_NAMES or tok in DIRECTIVES or SYSNAME.fullmatch(tok) or STANDARD_MACRO.match(tok):
        return tok
    if WORD.fullmatch(tok):
        return "<id>"
    if NUMBER.match(tok):
        return "<number>"
    if tok.startswith('"'):
        return "<string>"
    if tok.startswith("`"):
        return "<macro>" if len(tok) > 1 else tok
    return tok


def text_at(err):
    """The source text from the diagnostic's position to the end of its line.
    An "expected X" diagnostic points just behind the previous token, so
    blanks are skipped to reach the token that was found instead."""
    text = source_line(err["file"], err["line"])
    return text[max(err["column"] - 1, 0):].lstrip(" \t")


def lexeme_at(err):
    """What stands at the diagnostic's position, when the message does not
    say: the character the lexer refused, with what follows it when that
    decides the construct."""
    here = text_at(err)
    if not here:
        return ""
    if here[0] == "'":
        if here[1:2] == "{":
            return "'{"                                   # assignment pattern
        if re.match(r"'[sS]?[bBoOdDhH]", here):
            return "'<base>"                              # based literal: 4'b1010, 'h3f
        return "'"
    if here[0] == "\\":
        return "\\<escaped identifier>" if here[1:2].strip() else "\\"
    if here.startswith("(*") and not here.startswith("(*)"):
        return "(*"                                       # attribute instance
    return here[0]


def statement_head(err):
    """The first token of the statement the diagnostic points into: the text
    of its line from the last `;` before the error column."""
    text = source_line(err["file"], err["line"])
    if not text:
        return ""
    col = max(err["column"] - 1, 0)
    cut = text[:col].rfind(";")
    segment = text[cut + 1:] if cut >= 0 else text
    m = FIRST_TOKEN.match(segment)
    if not m:
        return ""
    return generalise(m.group(1))


PARSE_CODES = {"VA0201", "VA0202", "VA0203", "VA0204", "VA0205", "VA0207"}
# "expected X, found Y" says too little alone; the statement's first token is added.
HEADED_CODES = {"VA0201", "VA0202", "VA0203", "VA0204"}


def feature_of(err):
    """One line that names what a diagnostic is about, the same for every
    fixture that hits the same gap: the code and the message with user
    identifiers and literals replaced. Where the message alone does not name
    the construct, what the source holds at that position is added: the
    character the lexer refused, and for parse errors the first token of the
    statement they occur in."""
    code = err["code"]
    msg = TICKED.sub(lambda m: "`" + generalise(m.group(1)) + "`", err["message"])
    msg = re.sub(r'"[^"]*"', "<string>", msg)
    if code not in PARSE_CODES:
        msg = re.sub(r"(?<![A-Za-z_`<])[0-9]+(\.[0-9]+)?([eE][-+]?[0-9]+)?\b", "<n>", msg)
    if code == "VA0001" or "an invalid token" in msg:
        lex = lexeme_at(err)
        if code == "VA0001" and lex:
            msg = "invalid character `%s` in source text" % lex
        elif lex:
            msg = msg.replace("an invalid token", "an invalid token `%s`" % lex)
    elif code in PARSE_CODES and "found `(`" in msg and lexeme_at(err) == "(*":
        msg = msg.replace("found `(`", "found `(*`")
    key = code + " " + msg
    if code in HEADED_CODES or (code == "VA0207" and "net declaration" in msg):
        head = statement_head(err)
        if head and ("`" + head + "`") not in msg:
            key += "  [in a statement starting with `" + head + "`]"
    return key


# --------------------------------------------------------------------------
# Verdicts
# --------------------------------------------------------------------------

VERDICTS = ["pass", "accepted-unverified", "rejected-unverified", "fail", "crash", "timeout", "unsupported"]
# Higher is better; used by --compare only.
RANK = {"pass": 4, "accepted-unverified": 3, "rejected-unverified": 3, "unsupported": 2,
        "fail": 1, "timeout": 0, "crash": 0}


def got_of(o):
    if o.kind == "crash":
        return "crash:" + o.sig
    return o.kind


def judge_ran(sp, ro):
    """(verdict, detail) of a fixture that compiled and was run."""
    if ro is None:
        return "accepted-unverified", "not run"
    if ro.status == "timeout":
        return "timeout", "in the run"
    if ro.crashed():
        return "crash", "in the run"
    if ro.status == RUN_SKIP:
        head = (ro.err or ro.out).strip().split("\n")[-1][:200]
        return "accepted-unverified", "run skipped (exit 77): " + (head or "the runner cannot express this testbench")
    met, why, evidence = judge_run(sp, ro, None)
    if not met:
        return "fail", "run: " + why
    if not evidence:
        return "accepted-unverified", "ran with exit 0; the fixture gives nothing else to judge"
    return "pass", "run: " + "; ".join(evidence)


def judge(expected, o, twins, sp=None, ro=None):
    """(verdict, detail). `twins` is [(relative path, Outcome or None, is a
    reject fixture itself, verdict of the twin's own run or None)] for a
    reject fixture, else empty. `ro` is the RunOutcome of a fixture that
    compiled, where one was made."""
    if o.kind == "timeout":
        return "timeout", ""
    if o.kind == "crash":
        return "crash", ""
    accepted = o.kind == "accepted"
    if expected == "accept":
        return ("pass", "") if accepted else ("fail", "legal input refused")
    if expected == "run":
        if not accepted:
            return "fail", "legal input refused"
        return judge_ran(sp, ro) if sp is not None else ("accepted-unverified", "behaviour not checked")
    if expected == "reject-run":
        # "compiles, and the run must fail": a compile-time refusal is wrong.
        if not accepted:
            return "fail", "must compile (the run is what fails)"
        return judge_ran(sp, ro) if sp is not None else ("accepted-unverified", "the failing run was not checked")
    assert expected == "reject"
    if accepted:
        # Not refused by the compiler. The suite's harness also takes a refusal by
        # the run; that is only tied to the rule when the legal twin passes its run.
        if ro is None or ro.status in ("timeout", RUN_SKIP) or ro.crashed() or not 1 <= ro.status <= 125:
            return "fail", "illegal input accepted"
        notes = []
        for rel, to, twin_rejects, twin_run in twins:
            if twin_run == "pass":
                return "pass", "refused by the run (exit %d); legal twin %s passes its run" % (ro.status, rel)
            notes.append("twin %s: %s" % (rel, twin_run or "not run"))
        return "rejected-unverified", "refused by the run (exit %d); %s" % (ro.status, "; ".join(notes) or "no legal twin named")
    first = o.errors[0]["code"] if o.errors else ""
    if not o.errors:
        return "rejected-unverified", "refused without a coded diagnostic"
    if first in UNIMPLEMENTED_CODES:
        return "rejected-unverified", "refused as not implemented"
    if first in DRIVER_CODES:
        return "rejected-unverified", "refused for a missing file"
    if not twins:
        return "rejected-unverified", "no legal twin named"
    notes = []
    for rel, to, twin_rejects, _ in twins:
        if to is None:
            notes.append("twin %s not found" % rel)
        elif twin_rejects:
            notes.append("twin %s is itself a reject fixture" % rel)
        elif to.kind == "accepted":
            return "pass", "legal twin %s compiles" % rel
        else:
            notes.append("twin %s: %s" % (rel, got_of(to)))
    return "rejected-unverified", "; ".join(notes)


# --------------------------------------------------------------------------
# docs/conformance/reasons.tsv: the rule behind a refusal, checked by our table
# --------------------------------------------------------------------------

REASON_MARK = "reason checked by our table"
REASON_COLUMNS = ["path", "clause", "rule", "expect", "twin"]


def read_reasons(path):
    """{fixture: (clause, rule, [(code, line)...], [[line, old, new]...])}.
    `expect` lists CODE@LINE: the first is the compiler's first error, every other
    one an error it reports too. `twin` is a JSON list of [line, old text, new
    text]; the old text occurs exactly once in the line (null: the whole line)."""
    table = {}
    lines = (read_text(path) or "").split("\n")
    if lines[0].split("\t") != REASON_COLUMNS:
        sys.exit("run.py: %s: the first line is not `%s`" % (path, " ".join(REASON_COLUMNS)))
    for n, line in enumerate(lines[1:], 2):
        if not line:
            continue
        try:
            name, clause, rule, expect, twin = line.split("\t")
            want = [(e.split("@")[0], int(e.split("@")[1])) for e in expect.split()]
            edits = json.loads(twin)
            if name in table or not want or not edits or not clause or not rule:
                raise ValueError("repeated or empty")
        except (ValueError, IndexError) as e:
            sys.exit("run.py: %s:%d: bad row (%s)" % (path, n, e))
        table[name] = (clause, rule, want, edits)
    return table


def edited(text, edits):
    """The twin's text, or None when an edit does not match the source. The
    `//! reject` lines go: the twin is legal."""
    lines = text.split("\n")
    for line, old, new in edits:
        if not 0 < line <= len(lines):
            return None
        if old is None:
            lines[line - 1] = new
        elif old and lines[line - 1].count(old) == 1:
            lines[line - 1] = lines[line - 1].replace(old, new)
        else:
            return None
    kept = []
    for line in lines:
        d = directive(line, "//!")
        kept.append("//" if d and re.match(r"(reject|reject-only|reject-run)\b", d) else line)
    return "\n".join(kept)


RUN_ERROR = re.compile(r"(?:error|fatal)\[(VA[0-9]{4})\][^\n]*\n\s*--> ([^\n]*):([0-9]+):[0-9]+")


def check_reason(runner, name, path, lang, o, ro, entry, no_run=False):
    """(verdict, detail) of a refused reject fixture that has a row in the table."""
    clause, rule, want, edits = entry
    base = os.path.basename(path)
    if o.kind == "rejected":
        # An error in a macro's text is at the text and at the call: either may be the line.
        def place(e):
            return (e["code"], e["use"] if (e["code"], e["use"]) in want else e["line"])
        got = [place(e) for e in o.errors if os.path.basename(e["file"]) == base]
        first = place(o.errors[0]) if o.errors else None
    else:                          # accepted by the compiler, refused by its run
        got = [(c, int(n)) for c, f, n in RUN_ERROR.findall(ro.out + "\n" + ro.err) if os.path.basename(f) == base]
        first = got[0] if got else None
    if first != want[0]:
        return "rejected-unverified", "our table: %s expected on line %d (%s), but the first error is %s" % (
            want[0][0], want[0][1], clause, "%s on line %d" % first if first else "without a code")
    lost = [w for w in want if w not in got]
    if lost:
        return "rejected-unverified", "our table: %s on line %d (%s) is not reported" % (lost[0] + (clause,))
    text = read_text(path)
    twin = edited(text, edits) if text is not None else None
    if twin is None:
        return "rejected-unverified", "our table: an edit of the twin does not match the source"
    home = os.path.dirname(path)
    work = tempfile.mkdtemp(prefix="twin.", dir=runner.scratch)
    tpath = os.path.join(work, base)
    with open(tpath, "w", encoding="utf-8", newline="") as f:
        f.write(twin)
    sp = parse_spec(tpath)
    to = runner.compile(tpath, lang, sp.files, home)
    if to.kind != "accepted":
        e = to.errors[0] if to.errors else None
        return "rejected-unverified", "our table: the twin is not accepted (%s%s)" % (
            got_of(to), ": %s on line %d: %s" % (e["code"], e["line"], e["message"]) if e else "")
    # `ok=` in a comment is no check (conform.c counts it; for a twin the code decides).
    code = "\n".join(l for l in twin.split("\n") if not l.lstrip().startswith("//"))
    checks = "`CHECK" in code or "ok=" in code
    if not no_run and (checks or o.kind == "accepted"):
        tro = runner.run(tpath, lang, sp.files, None, home)
        if tro.status != 0:
            return "rejected-unverified", "our table: the twin compiles, but its run ends with %s" % (tro.status,)
        if checks and judge_ran(sp, tro)[0] != "pass":
            return "rejected-unverified", "our table: the twin compiles, but its run fails"
    return "pass", "%s: %s %s" % (REASON_MARK, clause, " ".join("%s@%d" % w for w in want))


COLUMNS = ["path", "language", "clause", "expected", "got", "verdict", "code",
           "stage", "message", "feature", "blockers", "detail"]


def clean(s):
    return re.sub(r"[\t\r\n]+", " ", s)


def run_suite(args, only=None):
    tests_root = os.path.join(os.path.abspath(args.suite), "tests")
    if not os.path.isdir(tests_root):
        sys.exit("run.py: %s has no tests/ directory" % args.suite)
    vamsc = os.path.abspath(args.vamsc)
    if not os.access(vamsc, os.X_OK):
        sys.exit("run.py: %s is not an executable" % args.vamsc)
    stdlib = os.path.abspath(args.stdlib or os.path.join(os.path.dirname(vamsc), "..", "stdlib"))
    if not os.path.isdir(stdlib):
        sys.exit("run.py: no standard-definitions directory at %s (give --stdlib)" % stdlib)

    fixtures = discover(tests_root)
    total_found = len(fixtures)
    if args.filter:
        fixtures = [f for f in fixtures if args.filter in f[0]]
    if only is not None:
        fixtures = [f for f in fixtures if f[0] in only]
    if not fixtures and only is not None:
        return [], total_found, None
    if not fixtures:
        sys.exit("run.py: no fixture matches")
    specs = {name: parse_spec(path) for name, path, _ in fixtures}
    reasons = {} if args.no_reasons else read_reasons(args.reasons)
    known_names = {f[0] for f in discover(tests_root)} if reasons and not args.filter and only is None else None
    if known_names is not None:
        for name in sorted(set(reasons) - known_names):
            print("run.py: %s: no such fixture in this suite: %s" % (args.reasons, name), file=sys.stderr)

    scratch = tempfile.mkdtemp(prefix="vamsc-conformance.")
    runner = Runner(vamsc, stdlib, tests_root, args.timeout, args.mem_mib, not args.no_emit, scratch, args.via)
    if args.vpi_apps:
        if args.vpi_include:
            runner.vpi_include = os.path.abspath(args.vpi_include)
        if not os.path.isfile(os.path.join(runner.vpi_include, "vpi_user.h")):
            sys.exit("run.py: --vpi-apps: no vpi_user.h in %s (give --vpi-include)" % runner.vpi_include)
        # The applications get no network: every build and run is inside a new network namespace.
        if subprocess.call(["unshare", "-n", "--", "true"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) != 0:
            sys.exit("run.py: --vpi-apps needs `unshare -n` (a network namespace) to run the suite's applications")
        runner.isolate = ["unshare", "-n", "--"]
        if args.vpi_log:
            os.makedirs(args.vpi_log, exist_ok=True)
            runner.vpi_log = os.path.abspath(args.vpi_log)
    outcomes = {}
    done = [0]
    progress_lock = threading.Lock()

    runs = {}

    def one(fx):
        name, path, lang = fx
        o = runner.compile(path, lang, specs[name].files) if lang in XLANG else None
        if lang == "vpi" and args.vpi_apps:
            runs[name] = runner.run_vpi(path if path.endswith(".c") else vpi_application_of(path))
        # A fixture that compiled is executed: its transcript is what is judged.
        if o is not None and o.kind == "accepted" and not args.no_run:
            runs[name] = runner.run(path, lang, specs[name].files, specs[name].vcd[0] if specs[name].vcd else None)
        with progress_lock:
            done[0] += 1
            if not args.quiet and (done[0] % 250 == 0 or done[0] == len(fixtures)):
                print("  ran %d of %d" % (done[0], len(fixtures)), file=sys.stderr, flush=True)
        return name, o

    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            for name, o in pool.map(one, fixtures):
                outcomes[name] = o

            # The legal twins of the refused reject fixtures.
            def twin(job):
                name, path, lang, rel = job
                tpath = os.path.normpath(os.path.join(os.path.dirname(path), rel))
                if not tpath.startswith(tests_root + os.sep) or not os.path.isfile(tpath):
                    return (name, rel), (None, False, None)
                tname = os.path.relpath(tpath, tests_root)
                tlang = tname.split(os.sep, 1)[0]
                if tlang not in XLANG or tpath.endswith((".c", ".sp")):
                    return (name, rel), (None, False, None)
                tspec = parse_spec(tpath)
                to = runner.compile(tpath, tlang, tspec.files)
                trun = None
                # A twin's own run matters only for a fixture that the compiler accepted.
                if outcomes[name].kind == "accepted" and to.kind == "accepted" and not tspec.reject and not args.no_run:
                    trun = judge_ran(tspec, runner.run(tpath, tlang, tspec.files, tspec.vcd[0] if tspec.vcd else None))[0]
                return (name, rel), (to, tspec.reject, trun)

            jobs = [(name, path, lang, rel) for name, path, lang in fixtures
                    if lang in XLANG and specs[name].reject and outcomes[name].kind in ("rejected", "accepted")
                    for rel in specs[name].neighbours]
            twin_results = dict(pool.map(twin, jobs))

            # The reasons of the refusals that no twin of the suite settles.
            def reason(fx):
                name, path, lang = fx
                tw = [(rel,) + twin_results[(name, rel)] for rel in specs[name].neighbours if (name, rel) in twin_results]
                v = judge(expected_of(specs[name]), outcomes[name], tw, specs[name], runs.get(name))
                if v[0] != "rejected-unverified":
                    return name, None
                return name, check_reason(runner, name, path, lang, outcomes[name], runs.get(name), reasons[name], args.no_run)

            reason_results = dict(pool.map(reason, [f for f in fixtures if f[0] in reasons and outcomes[f[0]] is not None]))
    finally:
        shutil.rmtree(scratch, ignore_errors=True)

    rows = []
    for name, path, lang in fixtures:
        sp = specs[name]
        expected = expected_of(sp)
        clause = ",".join(sp.clauses)
        o = outcomes[name]
        if lang == "vpi" and args.vpi_apps:
            # A design named by a `.c` runs as the `.c` and is judged by its lines (conform.c: app_of).
            cpath = path if path.endswith(".c") else vpi_application_of(path)
            csp = parse_spec(cpath)
            ro, why = runs[name]
            if ro is None:
                verdict, detail = "fail", why
            else:
                verdict, detail = judge_ran(csp, ro)
                if verdict != "pass":
                    tail = [l for l in (ro.err or ro.out).strip().split("\n") if l.strip()]
                    detail += "; stderr: " + (tail[-1][:300] if tail else "(empty)")
            rows.append(dict(path=name, language=lang, clause=",".join(csp.clauses), expected=expected_of(csp),
                             got="ran" if ro is not None else "not-run", verdict=verdict, code="", stage="",
                             message="", feature="", blockers="", detail=detail))
            continue
        if o is None:
            what = "a VPI application (C)" if lang == "vpi" else "a SPICE deck"
            rows.append(dict(path=name, language=lang, clause=clause, expected=expected, got="not-run",
                             verdict="unsupported", code="", stage="", message="", feature="", blockers="",
                             detail=what + ": not an input vamsc takes"))
            continue
        twins = [(rel,) + twin_results[(name, rel)] for rel in sp.neighbours if (name, rel) in twin_results]
        verdict, detail = reason_results.get(name) or judge(expected, o, twins, sp, runs.get(name))
        first = o.errors[0] if o.errors else None
        feats = []
        for e in o.errors:
            f = feature_of(e)
            if f not in feats:
                feats.append(f)
        notes = [detail] if detail else []
        if o.emit == "failed":
            notes.append("failed in the --emit=lib step")
        elif o.emit == "nothing":
            notes.append("emit: nothing to generate (VA0904)")
        elif o.emit == "unimplemented":
            notes.append("emit: back end gap (VA0902): " + o.emit_note[:120])
        ro = runs.get(name)
        if ro is not None and verdict in ("crash", "timeout") and o.kind == "accepted":
            notes.append("run: " + (ro.sig or str(ro.status)) + " " + (ro.err or ro.out).strip().split("\n")[0][:300])
        if sp.unmapped:
            notes.append("unmapped //@ " + " ".join(sorted(set(sp.unmapped))))
        if sp.bad:
            notes.append(sp.bad)
        if o.kind in ("crash", "timeout") or (not first and o.kind == "rejected"):
            notes.append("stderr: " + (o.stderr_head[:300] or "(empty)"))
        rows.append(dict(path=name, language=lang, clause=clause, expected=expected, got=got_of(o),
                         verdict=verdict, code=first["code"] if first else "",
                         stage=("emit" if o.emit == "failed" else first["stage"] if first else ""),
                         message=first["message"] if first else "",
                         feature=feats[0] if feats else "",
                         blockers=" || ".join(feats[:8]) + (" || ..." if len(feats) > 8 else ""),
                         detail="; ".join(notes)))
    for r in rows:   # a table that does not name the directory of one machine's checkout
        r["message"], r["detail"] = r["message"].replace(tests_root + "/", ""), r["detail"].replace(tests_root + "/", "")
    return rows, total_found, runner


# --------------------------------------------------------------------------
# Output
# --------------------------------------------------------------------------

def write_tsv(path, rows):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\t".join(COLUMNS) + "\n")
        for r in rows:
            f.write("\t".join(clean(str(r[c])) for c in COLUMNS) + "\n")


def read_tsv(path):
    with open(path, "r", encoding="utf-8") as f:
        lines = f.read().split("\n")
    head = lines[0].split("\t")
    return [dict(zip(head, l.split("\t"))) for l in lines[1:] if l]


def chapter_of(name):
    """The chapter directory of a fixture: tests/<language>/<chapter>/..."""
    parts = name.split("/")
    return parts[0] + "/" + (parts[1] if len(parts) > 2 else "(top)")


def table(rows, key, title):
    tally = collections.OrderedDict()
    for r in rows:
        tally.setdefault(key(r), collections.Counter())[r["verdict"]] += 1
    width = max([len(title)] + [len(k) for k in tally])
    head = ["total"] + VERDICTS
    out = [title.ljust(width) + "".join(h.rjust(max(len(h) + 2, 7)) for h in head)]
    for k in sorted(tally):
        c = tally[k]
        vals = [sum(c.values())] + [c[v] for v in VERDICTS]
        out.append(k.ljust(width) + "".join(str(v).rjust(max(len(h) + 2, 7)) for v, h in zip(vals, head)))
    return "\n".join(out)


def print_summary(rows):
    print(table(rows, lambda r: r["language"], "suite language"))
    print()
    print(table(rows, lambda r: category_of(r["path"]), "category (as the suite reports)"))
    print()
    print(table(rows, lambda r: chapter_of(r["path"]), "chapter directory"))
    print()
    print("pass = justified; accepted-unverified and rejected-unverified are NOT passes (see --help).")
    ours = sum(1 for r in rows if r["verdict"] == "pass" and r["detail"].startswith(REASON_MARK))
    print("Of the passes, %d are refusals whose %s (docs/conformance/reasons.tsv), not by a twin the suite names." % (ours, "reason was checked by our table"))


def compare(rows, old_path):
    """Verdict changes against an earlier run, by fixture name (never by
    count: a count can stay put while one case is fixed and another breaks)."""
    old = {r["path"]: r["verdict"] for r in read_tsv(old_path)}
    better, worse, new = [], [], []
    for r in rows:
        was = old.get(r["path"])
        if was is None:
            new.append(r)
        elif was != r["verdict"]:
            # A VPI application run with --vpi-apps was `unsupported` in a run without it.
            up = RANK[r["verdict"]] >= RANK.get(was, 0) or (was == "unsupported" and r["language"] == "vpi")
            (better if up else worse).append((r, was))
    print()
    print("against %s: %d improved, %d regressed, %d not in the old run" % (old_path, len(better), len(worse), len(new)))
    for r, was in worse:
        print("  REGRESSED %s: %s -> %s  %s" % (r["path"], was, r["verdict"], r["code"]))
    for r, was in better[:200]:
        print("  improved  %s: %s -> %s" % (r["path"], was, r["verdict"]))
    if len(better) > 200:
        print("  ... and %d more improved" % (len(better) - 200))
    return 1 if worse else 0


def compare_via(args):
    """The interpreter and the compiled program must agree fixture by fixture. A fixture
    the compiler does not accept is never run, so its verdict cannot differ: only the
    accepted ones are built and run a second time, through --via (exe unless given:
    exe, lib or osdi). --known lists fixtures known to differ (one per line, then the
    reason); a listed fixture that agrees again is reported as stale."""
    other = args.via if args.via != "run" else "exe"
    args.via = "run"
    rows_run, total_found, _ = run_suite(args)
    accepted = {r["path"] for r in rows_run if r["got"] in ("accepted", "ran")}   # ran: a VPI application
    args.via = other
    rows_exe, _, runner = run_suite(args, only=accepted)
    if args.tsv:
        write_tsv(args.tsv, rows_run)
        base = args.tsv[:-4] if args.tsv.endswith(".tsv") else args.tsv
        write_tsv(base + "." + other + ".tsv", rows_exe)
    na = {}
    if runner is not None:
        tests_root = os.path.join(os.path.abspath(args.suite), "tests")
        na = {os.path.relpath(p, tests_root): why for p, why in runner.na.items()}
    known = {}
    if args.known:
        for line in (read_text(args.known) or "").split("\n"):
            line = line.strip()
            if line and not line.startswith("#"):
                parts = line.split(None, 1)
                known[parts[0]] = parts[1] if len(parts) > 1 else ""
    exe = {r["path"]: r for r in rows_exe}
    differ, listed, stale = [], [], []
    for r in rows_run:
        e = exe.get(r["path"])
        if e is None or r["path"] in na:
            continue
        if e["verdict"] != r["verdict"]:
            (listed if r["path"] in known else differ).append((r, e))
        elif r["path"] in known:
            stale.append(r["path"])
    passes = lambda rows: sum(1 for r in rows if r["verdict"] == "pass")
    print("--via=run: %d fixtures, %d pass; --via=%s: %d of them run again, %d pass there%s" %
          (len(rows_run), passes(rows_run), other, len(rows_exe), passes(rows_exe),
           "; %d with no library route (run as --via=exe, not compared)" % len(na) if na else ""))
    print("%d fixture(s) differ between --run and --via=%s%s:" % (len(differ), other, ", %d more listed in %s" % (len(listed), args.known) if listed else ""))
    for r, e in differ:
        print("  %s: run %s, %s %s  %s" % (r["path"], r["verdict"], other, e["verdict"], (e["detail"] or e["message"])[:200]))
    for p in stale:
        print("  STALE %s: listed in %s, but agrees now" % (p, args.known))
    return 1 if differ or stale else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vamsc", required=True, help="the compiler to measure, e.g. build/vamsc")
    ap.add_argument("--suite", required=True, help="a checkout of the VAMS Conformance Suite")
    ap.add_argument("--filter", default="", help="only fixtures whose name (path under tests/) contains this")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="fixtures compiled in parallel")
    ap.add_argument("--tsv", help="write one line per fixture here")
    ap.add_argument("--compare", metavar="OLD.tsv", help="list verdict changes against an earlier --tsv; exit 1 on a regression")
    ap.add_argument("--reasons", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "docs", "conformance", "reasons.tsv"),
                    help="the table of rules, expected diagnostics and twin edits for the reject fixtures without a usable "
                         "twin (default: docs/conformance/reasons.tsv)")
    ap.add_argument("--no-reasons", action="store_true", help="do not use that table: only the twins the suite names")
    ap.add_argument("--timeout", type=float, default=60.0, help="seconds per vamsc invocation (default 60)")
    ap.add_argument("--mem-mib", type=int, default=4096, help="address-space limit per vamsc invocation (default 4096)")
    ap.add_argument("--stdlib", help="directory holding disciplines.vams and constants.vams (default: <vamsc>/../stdlib)")
    ap.add_argument("--no-emit", action="store_true", help="skip the --emit=lib step on accepted input (check only)")
    ap.add_argument("--no-run", action="store_true", help="do not execute fixtures with `vamsc --run` (compile only)")
    ap.add_argument("--via", choices=("run", "exe", "lib", "osdi"), default="run",
                    help="how an analog run fixture is executed: run = `vamsc --run` (the interpreter); "
                         "exe = `vamsc --emit=exe` and the program it builds (the compiled code); "
                         "lib / osdi = that program running its testbench through a library of the same source "
                         "(`--emit=shared` / `--emit=osdi`, `./model --device=...`)")
    ap.add_argument("--known", help="with --compare-via: fixtures known to differ, one per line with the reason")
    ap.add_argument("--compare-via", action="store_true",
                    help="run every fixture through `vamsc --run`, then every fixture that compiled through "
                         "--via (default exe), and list the fixtures whose verdict differs "
                         "(exit 1 if one does); --tsv names the --via=run table, <name>.<via>.tsv is the other")
    ap.add_argument("--vpi-apps", action="store_true",
                    help="build the suite's VPI applications (.c) with the system C compiler ($CC, default cc) and "
                         "run them in `vamsc --run --vpi=`; untrusted code, so off by default: each one in a scratch "
                         "directory, under --timeout and --mem-mib, without a network")
    ap.add_argument("--vpi-include", help="directory holding vpi_user.h (default: <vamsc>/../include/vams/vpi)")
    ap.add_argument("--vpi-log", metavar="DIR",
                    help="with --vpi-apps: write each application's command, exit status, standard output and "
                         "standard error to DIR/<stem>.log")
    ap.add_argument("--quiet", action="store_true", help="no progress lines on stderr")
    args = ap.parse_args()
    args.jobs = max(1, args.jobs)
    if args.compare_via:
        return compare_via(args)

    rows, total_found, runner = run_suite(args)
    if args.tsv:
        write_tsv(args.tsv, rows)
    print_summary(rows)
    if args.filter:
        print("\nPARTIAL RUN: --filter %s selected %d of the suite's %d fixtures." % (shlex.quote(args.filter), len(rows), total_found))
    bugs = [r for r in rows if r["verdict"] in ("crash", "timeout")]
    if bugs:
        print("\n%d fixture(s) crashed vamsc or timed out:" % len(bugs))
        for r in bugs:
            print("  %s %s  %s" % (r["verdict"], r["path"], r["got"]))
    status = 0
    if args.compare:
        status = compare(rows, args.compare)
    return status


if __name__ == "__main__":
    sys.exit(main())
