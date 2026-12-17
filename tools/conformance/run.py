#!/usr/bin/env python3
"""Run vamsc over the VAMS Conformance Suite and judge every fixture.

    tools/conformance/run.py --vamsc build/vamsc --suite <suite checkout>
                             [--filter SUBSTR] [--jobs N] [--tsv out.tsv]
                             [--compare old.tsv] [--timeout S] [--no-emit]

What a fixture expects is read exactly as the suite's own harness reads it
(harness/conform.c): the `//!` and `//@` lines of the source and the
`<stem>.expected.*` files beside it. vamsc is then run as a compiler, and the
outcome is judged at the strongest level that needs no simulator:

    pass                 the expectation is met AND that can be justified:
                         * an accept-only fixture compiled, or
                         * a `//! reject` fixture was refused with a real
                           diagnostic while the legal twin it names with
                           `//! neighbour` compiled (so the refusal is caused
                           by what differs between the two).
    accepted-unverified  a run fixture (it has checks, a transcript or a
                         testbench) compiled. What it computes was NOT checked:
                         vamsc cannot run `$strobe`/`$display` or a testbench.
    rejected-unverified  a `//! reject` fixture was refused, but nothing shows
                         it was refused for the stated reason: it names no
                         legal twin, or vamsc refuses the twin too, or the
                         diagnostic says "not implemented".
    fail                 legal input refused, or illegal input accepted.
    crash                vamsc died on a signal, reported an internal
                         compiler error, or failed IR verification / code
                         generation (VA0901, VA0903).
    timeout              vamsc did not finish in --timeout seconds.
    unsupported          not an input vamsc takes: a VPI application (.c) or a
                         SPICE deck (.sp). Counted against the score, as the
                         suite counts a skip.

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
    text = read_text(path) or ""
    self_checks = "`CHECK" in text or "ok=" in text
    for line in text.split("\n"):
        at = directive(line, "//@")
        if at is not None:
            parts = at.split(None, 1)
            kw = parts[0] if parts else ""
            rest = parts[1] if len(parts) > 1 else ""
            if kw == "files":
                sp.files += rest.split()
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
        if kw in ("lrm", "inherited", "lrm-reject", "inherited-reject"):
            std = "lrm" if kw.startswith("lrm") else "1364"
            body = arg.replace("IEEE 1364-2005", " ").replace("annex ", "")
            for tok in re.split(r"[\s,]+", body):
                if CLAUSE.match(tok) and (std + ":" + tok) not in sp.clauses:
                    sp.clauses.append(std + ":" + tok)
        if kw not in META and not sp.needs_run:
            sp.needs_run, sp.run_why = True, "//! " + kw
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
UNIMPLEMENTED_CODES = {"VA0208", "VA0902"}
# Internal errors: the compiler found a bug in itself.
INTERNAL_CODES = {"VA0901", "VA0903"}
# The driver could not read its input: says nothing about the source.
DRIVER_CODES = {"VA1001", "VA0105"}
ICE_TEXT = "internal compiler error"


class Outcome:
    __slots__ = ("kind", "rc", "sig", "errors", "nwarn", "stderr_head", "argv", "emit")

    def __init__(self):
        self.kind = ""         # accepted | rejected | crash | timeout
        self.rc = None
        self.sig = ""
        self.errors = []       # dicts: code, stage, message, file, line, column, macro
        self.nwarn = 0
        self.stderr_head = ""
        self.argv = []
        self.emit = ""         # "", "ok", "nothing" or a short failure note


class Runner:
    def __init__(self, vamsc, stdlib, tests_root, timeout, mem_mib, emit, scratch):
        self.vamsc = vamsc
        self.stdlib = stdlib
        self.tests_root = tests_root
        self.include = os.path.join(tests_root, "include")
        self.timeout = timeout
        self.mem_kib = mem_mib * 1024
        self.emit = emit
        self.scratch = scratch
        self.memo = {}
        self.lock = threading.Lock()
        self.counter = 0
        self.env = dict(os.environ, NO_COLOR="1", LC_ALL="C")

    def base_argv(self, path, lang, files):
        d = os.path.dirname(path)
        return ([self.vamsc, "-x", XLANG[lang], "-I", self.include, "-I", d, "-I", self.stdlib,
                 "--error-format=json", "--color=never", "--verify-each", "-j", "1", path]
                + [os.path.join(d, f) for f in files])

    def spawn(self, argv, cwd):
        """Run one command under a timeout, an address-space limit and no
        core dump. Returns (status, stdout, stderr); status is the exit code,
        a negative signal number, or the string "timeout"."""
        sh = "ulimit -c 0; ulimit -v %d; exec \"$@\"" % self.mem_kib
        p = subprocess.Popen(["/bin/sh", "-c", sh, "sh"] + argv, cwd=cwd, env=self.env,
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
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
        return status, out.decode("utf-8", "replace"), err.decode("utf-8", "replace")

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
                                 "macro": exp[0].get("macro", "") if exp else ""})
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

    def compile(self, path, lang, files=()):
        """The outcome of compiling one source (memoised: a legal twin is
        often a fixture of its own)."""
        key = (path, lang, tuple(files))
        with self.lock:
            if key in self.memo:
                return self.memo[key]
            self.counter += 1
            work = os.path.join(self.scratch, str(self.counter))
        os.makedirs(work, exist_ok=True)
        argv = self.base_argv(path, lang, files)
        status, _, err = self.spawn(argv, work)
        o = self.classify(status, err, argv)
        if o.kind == "accepted" and self.emit:
            # The check above stops before code generation. Legal input must
            # also get through the back end, so build a library from it.
            eargv = argv + ["--emit=lib", "-O0", "-o", os.path.join(work, "libfixture.a")]
            estatus, _, eerr = self.spawn(eargv, work)
            e = self.classify(estatus, eerr, eargv)
            if e.kind == "accepted":
                o.emit = "ok"
            elif e.kind == "rejected" and e.errors and all(x["code"] == "VA0904" for x in e.errors):
                o.emit = "nothing"      # no contributions and no processes: nothing to generate
            else:
                e.emit = "failed"
                o = e
        shutil.rmtree(work, ignore_errors=True)
        with self.lock:
            self.memo[key] = o
        return o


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


def judge(expected, o, twins):
    """(verdict, detail). `twins` is [(relative path, Outcome or None, is a
    reject fixture itself)] for a reject fixture, else empty."""
    if o.kind == "timeout":
        return "timeout", ""
    if o.kind == "crash":
        return "crash", ""
    accepted = o.kind == "accepted"
    if expected == "accept":
        return ("pass", "") if accepted else ("fail", "legal input refused")
    if expected == "run":
        return ("accepted-unverified", "behaviour not checked") if accepted else ("fail", "legal input refused")
    if expected == "reject-run":
        # "compiles, and the run must fail": a compile-time refusal is wrong.
        return (("accepted-unverified", "the failing run was not checked") if accepted
                else ("fail", "must compile (the run is what fails)"))
    assert expected == "reject"
    if accepted:
        return "fail", "illegal input accepted"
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
    for rel, to, twin_rejects in twins:
        if to is None:
            notes.append("twin %s not found" % rel)
        elif twin_rejects:
            notes.append("twin %s is itself a reject fixture" % rel)
        elif to.kind == "accepted":
            return "pass", "legal twin %s compiles" % rel
        else:
            notes.append("twin %s: %s" % (rel, got_of(to)))
    return "rejected-unverified", "; ".join(notes)


COLUMNS = ["path", "language", "clause", "expected", "got", "verdict", "code",
           "stage", "message", "feature", "blockers", "detail"]


def clean(s):
    return re.sub(r"[\t\r\n]+", " ", s)


def run_suite(args):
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
    if not fixtures:
        sys.exit("run.py: no fixture matches")
    specs = {name: parse_spec(path) for name, path, _ in fixtures}

    scratch = tempfile.mkdtemp(prefix="vamsc-conformance.")
    runner = Runner(vamsc, stdlib, tests_root, args.timeout, args.mem_mib, not args.no_emit, scratch)
    outcomes = {}
    done = [0]
    progress_lock = threading.Lock()

    def one(fx):
        name, path, lang = fx
        o = runner.compile(path, lang, specs[name].files) if lang in XLANG else None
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
                    return (name, rel), (None, False)
                tname = os.path.relpath(tpath, tests_root)
                tlang = tname.split(os.sep, 1)[0]
                if tlang not in XLANG or tpath.endswith((".c", ".sp")):
                    return (name, rel), (None, False)
                tspec = parse_spec(tpath)
                return (name, rel), (runner.compile(tpath, tlang, tspec.files), tspec.reject)

            jobs = [(name, path, lang, rel) for name, path, lang in fixtures
                    if lang in XLANG and specs[name].reject and outcomes[name].kind == "rejected"
                    for rel in specs[name].neighbours]
            twin_results = dict(pool.map(twin, jobs))
    finally:
        shutil.rmtree(scratch, ignore_errors=True)

    rows = []
    for name, path, lang in fixtures:
        sp = specs[name]
        expected = expected_of(sp)
        clause = ",".join(sp.clauses)
        o = outcomes[name]
        if o is None:
            what = "a VPI application (C)" if lang == "vpi" else "a SPICE deck"
            rows.append(dict(path=name, language=lang, clause=clause, expected=expected, got="not-run",
                             verdict="unsupported", code="", stage="", message="", feature="", blockers="",
                             detail=what + ": not an input vamsc takes"))
            continue
        twins = [(rel,) + twin_results[(name, rel)] for rel in sp.neighbours if (name, rel) in twin_results]
        verdict, detail = judge(expected, o, twins)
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
            (better if RANK[r["verdict"]] >= RANK.get(was, 0) else worse).append((r, was))
    print()
    print("against %s: %d improved, %d regressed, %d not in the old run" % (old_path, len(better), len(worse), len(new)))
    for r, was in worse:
        print("  REGRESSED %s: %s -> %s  %s" % (r["path"], was, r["verdict"], r["code"]))
    for r, was in better[:200]:
        print("  improved  %s: %s -> %s" % (r["path"], was, r["verdict"]))
    if len(better) > 200:
        print("  ... and %d more improved" % (len(better) - 200))
    return 1 if worse else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vamsc", required=True, help="the compiler to measure, e.g. build/vamsc")
    ap.add_argument("--suite", required=True, help="a checkout of the VAMS Conformance Suite")
    ap.add_argument("--filter", default="", help="only fixtures whose name (path under tests/) contains this")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="fixtures compiled in parallel")
    ap.add_argument("--tsv", help="write one line per fixture here")
    ap.add_argument("--compare", metavar="OLD.tsv", help="list verdict changes against an earlier --tsv; exit 1 on a regression")
    ap.add_argument("--timeout", type=float, default=60.0, help="seconds per vamsc invocation (default 60)")
    ap.add_argument("--mem-mib", type=int, default=4096, help="address-space limit per vamsc invocation (default 4096)")
    ap.add_argument("--stdlib", help="directory holding disciplines.vams and constants.vams (default: <vamsc>/../stdlib)")
    ap.add_argument("--no-emit", action="store_true", help="skip the --emit=lib step on accepted input (check only)")
    ap.add_argument("--quiet", action="store_true", help="no progress lines on stderr")
    args = ap.parse_args()
    args.jobs = max(1, args.jobs)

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
