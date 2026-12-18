#!/usr/bin/env python3
"""Run vamsc's digital reference simulator over the IEEE 1364-2005 Verilog
fixtures of the VAMS Conformance Suite (tests/verilog) and judge each one.

    tools/conformance/run_digital.py --vamsc build/vamsc --suite <suite checkout>
                                     [--filter SUBSTR] [--jobs N] [--tsv out.tsv]
                                     [--compare old.tsv] [--timeout S]

This is the Verilog counterpart of run.py and shares its rules: what a
fixture expects is read exactly as the suite's own harness reads it
(harness/conform.c: the `//!` and `//@` lines and the `<stem>.expected.*`
files), the verdicts mean what run.py's --help says they mean, and the TSV has
run.py's columns, so `--compare` works across the two. Only how vamsc is
driven differs, because a Verilog design is elaborated and simulated by
`vamsc --run` (src/run/digital_*), not compiled through sema and AMIR:

    compile   vamsc -x verilog --run --stop-after=elab <src> [files]
              Every compile-time rule is checked (parsing, elaboration,
              sizing); nothing runs. Exit 0 = accepted.
    run       vamsc -x verilog --run <src> [files]
              in a scratch directory that holds links to the data files the
              source names (conform.c: link_inputs). Standard output is the
              transcript; it is compared with `<stem>.expected.txt` byte for
              byte, as conform.c's judge_output does.

A pass is a justified pass, as in run.py:
  * a run fixture elaborated, exited with the status it names, and its
    transcript holds what the fixture asks for;
  * an accept-only fixture elaborated;
  * a `//! reject` fixture was refused with a diagnostic that is not "not
    supported yet" (VA0800, VA0208, VA0902) while the legal twin it names
    with `//! neighbour` elaborates; without such a twin the verdict is
    rejected-unverified, never pass;
  * `//! expect vcd OUT == GOLD`: the two dumps are equal after the
    normalisation conform.c applies (vcd_norm), reimplemented here.

`//@ files` is passed on. The other `//@` options (`std`, `libmap`, `liblist`,
`protect-keys`, `negative-timing`) have no vamsc equivalent yet: they are
listed in the detail column as unmapped and the fixture is judged without
them. A VPI application (`.c`) is not an input vamsc
takes: unsupported, counted against the score as the suite counts a skip.

Only the Python standard library is used. The suite is read, never written.
Fixtures are never special-cased by name.
"""
import argparse
import concurrent.futures
import os
import re
import shlex
import shutil
import sys
import tempfile
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run as base  # noqa: E402  (the shared rules: Spec, parse_spec, judge, the TSV)

# "The simulator lacks this", never "your source is wrong".
base.UNIMPLEMENTED_CODES = set(base.UNIMPLEMENTED_CODES) | {"VA0800"}

# `//@` keys this runner turns into vamsc options: {"key": "--option="}. None yet:
# vamsc has no `--std`, `--libmap`, `-L`, `--protect-keys` or `--negative-timing`.
MAPPED = {}


def at_options(path):
    """The vamsc options of a fixture's `//@` lines, and the keys left unmapped."""
    opts, unmapped = [], []
    text = base.read_text(path) or ""
    for line in text.split("\n"):
        at = base.directive(line, "//@")
        if at is None:
            continue
        parts = at.split(None, 1)
        kw = parts[0] if parts else ""
        rest = parts[1].strip() if len(parts) > 1 else ""
        if kw == "files":
            continue
        if kw in MAPPED and rest:
            opts.append(MAPPED[kw] + rest.split()[0])
        elif kw in base.AT_KNOWN:
            unmapped.append(kw)
    return opts, unmapped


# --------------------------------------------------------------------------
# VCD comparison (conform.c: vcd_norm)
# --------------------------------------------------------------------------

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


class RunOutcome(base.RunOutcome):
    __slots__ = ("vcd_text",)

    def __init__(self, status, out, err, argv):
        base.RunOutcome.__init__(self, status, out, err, argv)
        self.vcd_text = None


def judge_run(sp, ro, work):
    """run.py's judge_run, with `//! expect vcd` judged."""
    vcd = sp.vcd
    sp.vcd = None
    try:
        met, why, evidence = _base_judge_run(sp, ro, work)
    finally:
        sp.vcd = vcd
    if not met or not vcd:
        return met, why, evidence
    gold_path = os.path.join(os.path.dirname(sp.path), vcd[1])
    gold = base.read_text(gold_path)
    got = getattr(ro, "vcd_text", None)
    if gold is None:
        return False, "`//! expect vcd`: no gold file %s" % vcd[1], evidence
    if got is None:
        return False, "the run wrote no %s" % vcd[0], evidence
    a, b = vcd_norm(got), vcd_norm(gold)
    if a is None or b is None or a != b:
        return False, "%s differs from %s after normalisation" % (vcd[0], vcd[1]), evidence
    evidence.append("%s equals %s (normalised as conform.c does)" % (vcd[0], vcd[1]))
    return True, "", evidence


_base_judge_run = base.judge_run
base.judge_run = judge_run


class Runner(base.Runner):
    """Drives `vamsc --run` for a Verilog design."""

    def __init__(self, vamsc, tests_root, timeout, mem_mib, scratch):
        base.Runner.__init__(self, vamsc, "", tests_root, timeout, mem_mib, False, scratch)
        self.options = {}     # path -> vamsc options of its `//@` lines

    def options_of(self, path):
        with self.lock:
            if path not in self.options:
                self.options[path] = at_options(path)[0]
            return self.options[path]

    def base_argv(self, path, lang, files):
        d = os.path.dirname(path)
        return ([self.vamsc, "-x", "verilog", "-I", self.include, "-I", d,
                 "--error-format=json", "--color=never", "-j", "1"] + self.options_of(path)
                + ["--run", "--stop-after=elab", path] + [os.path.join(d, f) for f in files])

    def run(self, path, lang, files=(), vcd_out=None):
        key = (path, lang, tuple(files))
        with self.lock:
            if key in self.run_memo:
                return self.run_memo[key]
            self.counter += 1
            work = os.path.join(self.scratch, str(self.counter))
        os.makedirs(work, exist_ok=True)
        d = os.path.dirname(path)
        text = base.read_text(path) or ""
        for word in set(re.findall(r"[A-Za-z0-9_.+-]+", text)):
            if "." in word and word not in (".", "..") and len(word) < 256:
                src = os.path.join(d, word)
                if os.path.isfile(src):
                    try:
                        os.symlink(src, os.path.join(work, word))
                    except OSError:
                        pass
        argv = ([self.vamsc, "-x", "verilog", "-I", self.include, "-I", d, "--color=never", "-j", "1"]
                + self.options_of(path) + ["--run", path] + [os.path.join(d, f) for f in files])
        status, out, err = self.spawn(argv, work)
        ro = RunOutcome(status, out, err, argv)
        if vcd_out:
            # Read through a link only if the run replaced it: a file the suite
            # ships under that name is not what the run wrote.
            p = os.path.join(work, vcd_out)
            if os.path.isfile(p) and not os.path.islink(p):
                ro.vcd_text = base.read_text(p)
        shutil.rmtree(work, ignore_errors=True)
        with self.lock:
            self.run_memo[key] = ro
        return ro


def run_suite(args):
    tests_root = os.path.join(os.path.abspath(args.suite), "tests")
    if not os.path.isdir(tests_root):
        sys.exit("run_digital.py: %s has no tests/ directory" % args.suite)
    vamsc = os.path.abspath(args.vamsc)
    if not os.access(vamsc, os.X_OK):
        sys.exit("run_digital.py: %s is not an executable" % args.vamsc)

    # The Verilog category as the suite reports it: everything under tests/verilog.
    fixtures = [f for f in base.discover(tests_root) if f[0].startswith("verilog/")]
    total_found = len(fixtures)
    if args.filter:
        fixtures = [f for f in fixtures if args.filter in f[0]]
    if not fixtures:
        sys.exit("run_digital.py: no fixture matches")
    specs = {}
    for name, path, _ in fixtures:
        sp = base.parse_spec(path)
        sp.path = path
        specs[name] = sp

    scratch = tempfile.mkdtemp(prefix="vamsc-digital-conformance.")
    runner = Runner(vamsc, tests_root, args.timeout, args.mem_mib, scratch)
    outcomes, runs = {}, {}
    done = [0]
    progress_lock = threading.Lock()

    def one(fx):
        name, path, lang = fx
        sp = specs[name]
        o = runner.compile(path, lang, sp.files) if lang == "verilog" else None
        if o is not None and o.kind == "accepted" and base.expected_of(sp) != "accept":
            runs[name] = runner.run(path, lang, sp.files, sp.vcd[0] if sp.vcd else None)
        with progress_lock:
            done[0] += 1
            if not args.quiet and (done[0] % 250 == 0 or done[0] == len(fixtures)):
                print("  ran %d of %d" % (done[0], len(fixtures)), file=sys.stderr, flush=True)
        return name, o

    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            for name, o in pool.map(one, fixtures):
                outcomes[name] = o

            def twin(job):
                name, path, lang, rel = job
                tpath = os.path.normpath(os.path.join(os.path.dirname(path), rel))
                if not tpath.startswith(tests_root + os.sep) or not os.path.isfile(tpath):
                    return (name, rel), (None, False, None)
                tname = os.path.relpath(tpath, tests_root)
                if tname.split(os.sep, 1)[0] != "verilog" or not tpath.endswith(".v"):
                    return (name, rel), (None, False, None)
                tspec = base.parse_spec(tpath)
                tspec.path = tpath
                to = runner.compile(tpath, "verilog", tspec.files)
                trun = None
                if outcomes[name].kind == "accepted" and to.kind == "accepted" and not tspec.reject:
                    trun = base.judge_ran(tspec, runner.run(tpath, "verilog", tspec.files, tspec.vcd[0] if tspec.vcd else None))[0]
                return (name, rel), (to, tspec.reject, trun)

            jobs = [(name, path, lang, rel) for name, path, lang in fixtures
                    if lang == "verilog" and specs[name].reject and outcomes[name].kind in ("rejected", "accepted")
                    for rel in specs[name].neighbours]
            twin_results = dict(pool.map(twin, jobs))
    finally:
        shutil.rmtree(scratch, ignore_errors=True)

    rows = []
    for name, path, lang in fixtures:
        sp = specs[name]
        expected = base.expected_of(sp)
        clause = ",".join(sp.clauses)
        o = outcomes[name]
        if o is None:
            rows.append(dict(path=name, language=lang, clause=clause, expected=expected, got="not-run",
                             verdict="unsupported", code="", stage="", message="", feature="", blockers="",
                             detail="a VPI application (C): not an input vamsc takes"))
            continue
        twins = [(rel,) + twin_results[(name, rel)] for rel in sp.neighbours if (name, rel) in twin_results]
        verdict, detail = base.judge(expected, o, twins, sp, runs.get(name))
        first = o.errors[0] if o.errors else None
        feats = []
        for e in o.errors:
            f = base.feature_of(e)
            if f not in feats:
                feats.append(f)
        notes = [detail] if detail else []
        ro = runs.get(name)
        if ro is not None and verdict in ("crash", "timeout") and o.kind == "accepted":
            notes.append("run: " + (ro.sig or str(ro.status)) + " " + (ro.err or ro.out).strip().split("\n")[0][:300])
        if ro is not None and verdict == "fail" and isinstance(ro.status, int) and ro.status != 0:
            head = [l for l in ro.err.split("\n") if l.strip()]
            if head:
                notes.append("stderr: " + head[0][:200])
        unmapped = at_options(path)[1]
        if unmapped:
            notes.append("unmapped //@ " + " ".join(sorted(set(unmapped))))
        if sp.bad:
            notes.append(sp.bad)
        if o.kind in ("crash", "timeout") or (not first and o.kind == "rejected"):
            notes.append("stderr: " + (o.stderr_head[:300] or "(empty)"))
        rows.append(dict(path=name, language=lang, clause=clause, expected=expected, got=base.got_of(o),
                         verdict=verdict, code=first["code"] if first else "",
                         stage=first["stage"] if first else "",
                         message=first["message"] if first else "",
                         feature=feats[0] if feats else "",
                         blockers=" || ".join(feats[:8]) + (" || ..." if len(feats) > 8 else ""),
                         detail="; ".join(notes)))
    return rows, total_found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vamsc", required=True, help="the compiler to measure, e.g. build/vamsc")
    ap.add_argument("--suite", required=True, help="a checkout of the VAMS Conformance Suite")
    ap.add_argument("--filter", default="", help="only fixtures whose name (path under tests/) contains this")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="fixtures run in parallel")
    ap.add_argument("--tsv", help="write one line per fixture here")
    ap.add_argument("--compare", metavar="OLD.tsv", help="list verdict changes against an earlier --tsv; exit 1 on a regression")
    ap.add_argument("--timeout", type=float, default=60.0, help="seconds per vamsc invocation (default 60)")
    ap.add_argument("--mem-mib", type=int, default=4096, help="address-space limit per vamsc invocation (default 4096)")
    ap.add_argument("--quiet", action="store_true", help="no progress lines on stderr")
    args = ap.parse_args()
    args.jobs = max(1, args.jobs)

    rows, total_found = run_suite(args)
    if args.tsv:
        base.write_tsv(args.tsv, rows)
    print(base.table(rows, lambda r: r["language"], "suite language"))
    print()
    print(base.table(rows, lambda r: base.chapter_of(r["path"]), "chapter directory"))
    print()
    print("pass = justified; accepted-unverified and rejected-unverified are NOT passes (see --help).")
    if args.filter:
        print("\nPARTIAL RUN: --filter %s selected %d of the %d Verilog fixtures." % (shlex.quote(args.filter), len(rows), total_found))
    bugs = [r for r in rows if r["verdict"] in ("crash", "timeout")]
    if bugs:
        print("\n%d fixture(s) crashed vamsc or timed out:" % len(bugs))
        for r in bugs:
            print("  %s %s  %s" % (r["verdict"], r["path"], r["got"]))
    status = 0
    if args.compare:
        status = base.compare(rows, args.compare)
    return status


if __name__ == "__main__":
    sys.exit(main())
