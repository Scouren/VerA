#!/usr/bin/env python3
"""Turn a run.py result (--tsv) into the baseline report.

    tools/conformance/report.py docs/conformance/baseline.tsv                 # Markdown on stdout
    tools/conformance/report.py docs/conformance/baseline.tsv \\
        --update docs/conformance/README.md --gaps docs/conformance/gaps.tsv

--update replaces the text between `<!-- generated:start -->` and
`<!-- generated:end -->` in the given file; --gaps writes every gap group,
singletons included, as TSV.

The report has three parts: the score tables, the gap list and the bug list.

The gap list groups the legal fixtures vamsc refused by the language feature
its FIRST diagnostic stands for. run.py has already reduced each diagnostic to
a key that is the same for every fixture hitting the same gap (`feature`
column). FEATURES below merges keys that are one feature seen through several
messages (`reg [3:0]`, `wire [3:0]`, `input [3:0]` are all "vectors") and
gives them a name; a key no rule matches is its own group under its own text.
The rules read diagnostics only, never fixture names.
"""
import argparse
import collections
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from run import REASON_MARK, VERDICTS, category_of, chapter_of, read_tsv  # noqa: E402

GATES = (r"(?:and|nand|or|nor|xor|xnor|buf|not|bufif0|bufif1|notif0|notif1|nmos|pmos|rnmos|rpmos|cmos|rcmos|"
         r"tran|rtran|tranif0|tranif1|rtranif0|rtranif1|pullup|pulldown)")
NETS = r"(?:wire|tri|tri0|tri1|triand|trior|trireg|wand|wor|supply0|supply1|uwire|wreal)"
PORTS = r"(?:input|output|inout)"
HEAD = r"  \[in a statement starting with `%s`\]$"

# (feature name, regular expression over run.py's `feature` key); first match wins.
FEATURES = [(name, re.compile(rx)) for name, rx in [
    # ---- lexical ----------------------------------------------------------------
    ("based and sized integer literals (`4'b1010`, `'h3f`)", r"`'<base>`"),
    ("assignment patterns / array literals (`'{...}`)", r"`'\{`"),
    ("concatenation and replication (`{a, b}`, `{4{x}}`)", r"^VA0001 invalid character `[{}]`|an invalid token `[{}]`"),
    ("escaped identifiers (`\\name `)", r"<escaped identifier>"),
    ("string literals with escapes or continuation (lexer)", r"^VA0002 "),
    ("number forms the lexer refuses", r"^VA0004 "),
    ("other characters the lexer refuses", r"^VA0001 |an invalid token"),
    # ---- preprocessor -----------------------------------------------------------
    ("compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...)",
     r"^VA0101 macro or directive `(?:pragma|unconnected_drive|nounconnected_drive|__LINE__|__FILE__|line|celldefine|"
     r"endcelldefine|resetall|default_nettype|default_discipline|default_transition|begin_keywords|end_keywords)`"),
    ("standard constants missing from constants.vams (`` `P_H ``, `` `P_CELSIUS0 ``, ...)",
     r"^VA0101 macro or directive `[MP]_"),
    # ---- top-level declarations ---------------------------------------------------
    ("`connectmodule` and `connectrules` (LRM 7.7, 7.8)", r"^VA0203 .*found keyword `connect(?:module|rules)`"),
    ("`paramset` (LRM 6.4)", r"^VA0203 .*found keyword `paramset`"),
    ("user-defined primitives: `primitive` ... `table` (1364 clause 8)", r"^VA0203 .*found identifier `primitive`"),
    ("`config` blocks and library map files (1364 clause 13)", r"^VA0203 .*found identifier `(?:config|library|include)`"),
    ("`macromodule`", r"`macromodule`"),
    # ---- attributes ---------------------------------------------------------------
    ("attribute instances `(* ... *)`", r"found `\(\*`"),
    # ---- module header ------------------------------------------------------------
    ("ANSI-style port declarations in the module header (`module m(input a, ...)`)",
     r"found keyword `" + PORTS + r"`" + HEAD % "module"),
    ("module parameter port list (`module m #(parameter ...)`)", r"found `#`" + HEAD % "module"),
    ("other module header forms", r"^VA020[12] .*" + HEAD % "module"),
    # ---- declarations ---------------------------------------------------------------
    ("vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`)",
     r"found `\[`" + HEAD % ("(?:reg|" + NETS + "|" + PORTS + "|electrical|voltage|current|logic|ddiscrete)")),
    ("array variables (`real x[0:3]`, `integer i[1:4]`) and memories (`reg [7:0] m [0:15]`)",
     r"expected `;`, found `\[`" + HEAD % "(?:real|integer|reg|time|realtime)"),
    ("array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`)",
     r"found `\[`" + HEAD % "(?:parameter|localparam)"),
    ("variable declaration with an initializer (`integer i = 0;`, `real x = 1.0;`, `reg r = 0;`)",
     r"expected `;`, found `=`" + HEAD % "(?:real|integer|reg|time|realtime)"),
    ("net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`)",
     r"found `(?:=|#|\()`" + HEAD % ("(?:" + NETS + "|electrical)")),
    ("typed port declarations (`output reg q`, `input integer i`, `input real x`)",
     r"found keyword `(?:reg|integer|real|time|realtime|wire|wreal|signed)`" + HEAD % PORTS),
    ("several parameters in one declaration (`parameter a = 1, b = 2;`)", r"found `,`" + HEAD % "(?:parameter|localparam)"),
    ("parameter `exclude` ranges", r"found keyword `exclude`"),
    ("`aliasparam`", HEAD % "aliasparam"),
    ("`specparam` and `specify` blocks, timing checks (1364 clauses 14, 15)",
     r"`specify`|" + HEAD % "specparam" + r"|`\$(?:setup|hold|setuphold|recovery|removal|recrem|skew|timeskew|fullskew|period|width|nochange)`"),
    ("derived natures (`nature child : parent`)", r"found `:`" + HEAD % "nature"),
    ("named events and event arrays (`event e;`)", HEAD % "event"),
    ("tasks (`task` ... `endtask`)", HEAD % "task" + r"|`(?:task|endtask)`"),
    ("net types beyond `wire` (`tri`, `wand`, `wor`, `supply0/1`, `trireg`, `uwire`, ...) and `time` variables",
     r"^VA0207 a net declaration with a discipline.*" + HEAD % ("(?:" + NETS + "|time|realtime)")
     + r"|^VA0204 .*found identifier `" + NETS + r"`"),
    ("gate and switch primitives (`and`, `nand`, `pullup`, `tran`, ...)",
     r"^VA0204 .*found identifier `" + GATES + r"`|" + HEAD % GATES + r"|cannot find module `" + GATES + r"`"
     r"|^VA0208 keyword `(?:or|and|not)`"),
    ("other declarations vamsc parses as a discipline net in Verilog", r"^VA0207 a net declaration with a discipline"),
    # ---- reserved, not implemented (VA0208) -----------------------------------------
    ("user-defined functions (`function` ... `endfunction`, `analog function`)", r"^VA0208 keyword `(?:function|endfunction)`"),
    ("`generate` / `genvar`", r"^VA0208 keyword `(?:generate|endgenerate|genvar)`"),
    ("`case` statements", r"^VA0208 keyword `(?:case|casex|casez|endcase|default)`"),
    ("loops: `for`, `while`, `repeat`, `forever`", r"^VA0208 keyword `(?:for|while|repeat|forever)`|" + HEAD % "(?:repeat|forever|wait|disable)"),
    ("`string` variables and parameters", r"^VA0208 keyword `string`"),
    ("`initial` where vamsc does not have it (analog `initial` blocks; `initial` in Verilog-A/AMS files)", r"^VA0208 keyword `initial`"),
    ("`defparam`", r"^VA0208 keyword `defparam`"),
    ("`ground` declarations", r"^VA0208 keyword `ground`"),
    ("declarations inside a named or unnamed block (`begin : b real x; ...`)", r"^VA0208 keyword `(?:real|integer|parameter|localparam|reg|time)`"),
    ("conditional generate constructs at module level (`if (P) begin ... end`) and other statements where a module item is expected",
     r"^VA0208 keyword `(?:if|else|begin|end|assign)`"),
    # ---- statements -----------------------------------------------------------------
    ("system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...)",
     r"^VA020[45] expected a (?:statement|module item), found system identifier|"
     r"^VA0201 expected `<\+`, `=` or `<=`, found system identifier"),
    ("event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`)",
     r"^VA020[45] expected a (?:statement|module item), found `@`|found `@`"),
    ("event expressions in `always @(...)` beyond a signal list (`cross(...)`, `absdelta(...)`, `driver_update`)", HEAD % "always"),
    ("delay control `#d` statements and intra-assignment delays", r"^VA020[45] expected a (?:statement|module item), found `#`"),
    ("delays on continuous assignments and instances (`assign #d`, `#(...)` on a gate)", r"found `#`"),
    ("continuous assignment forms (`assign (strong0, weak1) ...`, lists, vector targets)", HEAD % "assign"),
    # ---- hierarchy ------------------------------------------------------------------
    ("hierarchical system parameters on instances (`.$mfactor(...)`, `$xposition`, ...)",
     r"found system identifier `\$(?:mfactor|xposition|yposition|angle|hflip|vflip)`"),
    ("named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`)",
     r"^VA020[12] expected (?:an expression|`\)`|`;`|`\.`|an identifier), found (?:`\.`|number `<number>`)" + HEAD % "<id>"),
    ("instantiating a module from another source file (`//@ files`) or an unknown module", r"^VA0501 "),
    # ---- expressions ----------------------------------------------------------------
    ("built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...)",
     r"^VA0316 unknown function"),
    ("standard disciplines or natures missing from disciplines.vams (`voltage`, `current`, `rotational`, ...)",
     r"^VA0302 cannot find (?:discipline|nature) `(?!<id>)"),
    ("operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `|`, `^`, `~`, port access `I(<p>)`, ...)",
     r"^VA020[12] expected (?:an expression|`;`|an identifier), found `(?:<|>|&|\||\^|~|!|\*)`"),
    ("instance arrays (`u[3:0] (...)`), indexing and part-selects (`a[i]`, `a[3:0]`)",
     r"found `\[`" + HEAD % "(?:<id>|analog|assign|if)" + r"|expected `<\+`, `=` or `<=`, found `\[`"),
    ("flow probes: reading `I(a,b)` on the right-hand side", r"^VA0902 reading a flow"),
]]


def feature_name(key):
    for name, rx in FEATURES:
        if rx.search(key):
            return name
    return key


def md(s):
    """Text safe inside a Markdown table cell."""
    return s.replace("|", "\\|")


def code_span(s):
    """`s` as an inline code span, whatever backticks it holds."""
    s = s.replace("|", "\\|")
    return "`` " + s + " ``" if "`" in s else "`" + s + "`"


def clause_prefix(c, depth=2):
    std, num = c.split(":", 1)
    num = num.split(":")[0]
    return ("LRM " if std == "lrm" else "1364 ") + ".".join(num.split(".")[:depth])


def top_clauses(rows, n=3):
    c = collections.Counter()
    for r in rows:
        for cl in {clause_prefix(x) for x in r["clause"].split(",") if x}:
            c[cl] += 1
    return ", ".join("%s (%d)" % kv for kv in c.most_common(n)) or "-"


# The report's three sections; tests/spice (Annex E) is judged as Verilog-AMS,
# which is where the suite's own report files it.
SECTIONS = [("Verilog-A", ("verilog-a",)), ("Verilog", ("verilog",)), ("Verilog-AMS", ("verilog-ams", "spice"))]


def score_table(rows, key, title, order=None):
    tally = collections.OrderedDict()
    for r in rows:
        c = tally.setdefault(key(r), collections.Counter())
        c[r["verdict"]] += 1
        c["ours"] += r["verdict"] == "pass" and r["detail"].startswith(REASON_MARK)
    heads = ["pass", "of them by our table"] + VERDICTS[1:]
    cells = ["pass", "ours"] + VERDICTS[1:]
    out = ["| %s | total | %s |" % (title, " | ".join(heads)), "|---|" + "---:|" * (len(heads) + 1)]
    for k in (order or sorted(tally)):
        if k not in tally:
            continue
        c = tally[k]
        out.append("| %s | %d | %s |" % (k, sum(c[v] for v in VERDICTS), " | ".join(str(c[v]) for v in cells)))
    return "\n".join(out)


def gap_groups(rows, langs):
    """The gap groups of one section: {feature: {"legal": rows, "reject": rows, "keys": Counter}}.
    A group exists only where a LEGAL fixture was refused; the reject fixtures
    refused with the same feature are attached to it (they are blocked by the
    same gap, whatever else they need)."""
    legal = [r for r in rows if r["language"] in langs and r["verdict"] == "fail" and r["got"] == "rejected"]
    rejects = [r for r in rows if r["language"] in langs and r["verdict"] == "rejected-unverified"]
    groups = collections.OrderedDict()
    for r in legal:
        g = groups.setdefault(feature_name(r["feature"]), {"legal": [], "reject": [], "keys": collections.Counter()})
        g["legal"].append(r)
        g["keys"][r["feature"]] += 1
    other = []
    for r in rejects:
        name = feature_name(r["feature"])
        if name in groups:
            groups[name]["reject"].append(r)
        else:
            other.append(r)
    ranked = sorted(groups.items(), key=lambda kv: (-(len(kv[1]["legal"]) + len(kv[1]["reject"])), kv[0]))
    return ranked, other


def breakdown(keys, n=4):
    """The raw diagnostics merged into a group, most frequent first."""
    if len(keys) <= 1:
        return ""
    parts = ["%d x %s" % (v, code_span(k)) for k, v in keys.most_common(n)]
    more = len(keys) - n
    return "; ".join(parts) + ("; and %d more" % more if more > 0 else "")


def examples(group):
    rs = sorted(group["legal"], key=lambda r: r["path"])
    return [rs[0], rs[len(rs) // 2]] if len(rs) > 1 else rs


def message_of(group):
    """The first diagnostic, verbatim, of a fixture with the group's most common key."""
    key = group["keys"].most_common(1)[0][0]
    r = next(r for r in sorted(group["legal"], key=lambda r: r["path"]) if r["feature"] == key)
    return r["code"] + " " + r["message"]


def command(r, emit=False):
    lang = {"spice": "verilog-ams"}.get(r["language"], r["language"])
    d = os.path.dirname(r["path"])
    cmd = ("build/vamsc -x %s -I $SUITE/tests/include -I $SUITE/tests/%s -I stdlib --verify-each $SUITE/tests/%s"
           % (lang, d, r["path"]))
    if emit:
        cmd += " --emit=lib -O0 -o /tmp/fixture.a"
    return cmd


def report(rows, min_count):
    out = []
    w = out.append
    judged = [r for r in rows if r["language"] in ("verilog", "verilog-a", "verilog-ams", "spice")]

    w("## Baseline score\n")
    w("One row per language as the suite's own report files a fixture (`$SUITE/tools/report.py`: by its directory under "
      "`tests/`, Annex E `$SUITE/tests/spice` with Verilog-AMS, a `.sp` deck under SPICE). `pass` is the only column that "
      "is a pass. *Of them by our table*: refusals the suite names no usable legal twin for, whose reason was "
      "checked by our own table (`reasons.tsv`: rule, code, line and a legal twin of ours); they are part of `pass`, "
      "and nothing in the suite confirms them.\n")
    w(score_table(rows, lambda r: category_of(r["path"]), "language",
                  ["Verilog-A", "Verilog", "Verilog-AMS", "SPICE"]))
    w("\nBy the directory a fixture is filed under, with VPI applications (`.c`) and SPICE decks (`.sp`) apart:\n")
    w(score_table(rows, lambda r: r["language"], "suite language"))
    tally = collections.Counter((r["expected"], r["got"].split(":")[0]) for r in judged)
    w("\nWhat the %d fixtures vamsc can be given expect, and what vamsc did:\n" % len(judged))
    w("| expected | fixtures | accepted | refused | crashed | timed out |")
    w("|---|---:|---:|---:|---:|---:|")
    for e in ("accept", "run", "reject", "reject-run"):
        n = sum(v for (x, _), v in tally.items() if x == e)
        w("| %s | %d | %d | %d | %d | %d |" % (e, n, tally[(e, "accepted")], tally[(e, "rejected")],
                                              tally[(e, "crash")], tally[(e, "timeout")]))
    w("\n### By chapter\n")
    w(score_table(judged + [r for r in rows if r["language"] == "vpi"], lambda r: chapter_of(r["path"]), "chapter directory"))

    w("\n## Bugs to fix first: crashes, hangs and internal errors\n")
    bugs = [r for r in rows if r["verdict"] in ("crash", "timeout")]
    if not bugs:
        w("None: vamsc neither crashed, hung nor reported an internal error on any fixture.\n")
    else:
        w("%d fixture(s). `SUITE` is the suite checkout; run from the vamsc tree.\n" % len(bugs))
        for r in bugs:
            emit = "--emit=lib" in r["detail"]
            w("* `%s` (%s, expects %s): **%s**%s. %s" % (
                r["path"], r["language"], r["expected"], r["got"],
                ", in code generation (the check-only run passed)" if emit else "",
                md(r["detail"].split("stderr: ", 1)[-1])))
            w("\n      " + command(r, emit) + "\n")

    w("## The gap list\n")
    w("Legal fixtures vamsc refused, grouped by the feature its **first** diagnostic stands for, most fixtures "
      "first. `legal` counts the legal fixtures; `+reject` counts the `//! reject` fixtures refused at the same "
      "gap (they are `rejected-unverified`: refused, but for the gap, not for the rule they test). A fixture is "
      "counted once, under its first diagnostic, so a group's count is the number of fixtures that get *past this "
      "point* when the feature lands, not the number that then pass: most need more than one feature. Groups "
      "under %d fixtures are in `gaps.tsv` only.\n" % min_count)
    all_gaps = []
    combined = collections.OrderedDict()
    for title, langs in SECTIONS:
        for name, g in gap_groups(rows, langs)[0]:
            c = combined.setdefault(name, collections.OrderedDict())
            c[title] = (len(g["legal"]), len(g["reject"]))
    w("### All three languages: the largest groups\n")
    w("| # | legal | +reject | missing feature | Verilog-A | Verilog | Verilog-AMS |")
    w("|---:|---:|---:|---|---:|---:|---:|")
    order = sorted(combined.items(), key=lambda kv: (-sum(a + b for a, b in kv[1].values()), kv[0]))
    for i, (name, by) in enumerate(order[:20], 1):
        w("| %d | %d | %d | %s | %s |" % (
            i, sum(a for a, _ in by.values()), sum(b for _, b in by.values()), md(name),
            " | ".join("%d + %d" % by[t] if t in by else "-" for t, _ in SECTIONS)))
    w("\nPer-language cells are `legal + reject`. The tables below give clauses, examples and messages.\n")
    for title, langs in SECTIONS:
        ranked, other = gap_groups(rows, langs)
        sect = [r for r in rows if r["language"] in langs]
        nlegal = sum(len(g["legal"]) for _, g in ranked)
        w("### %s\n" % title)
        w("%d legal fixtures refused, in %d groups; %d reject fixtures refused at one of the same gaps, %d refused "
          "with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin "
          "compiles).\n" % (nlegal, len(ranked), sum(len(g["reject"]) for _, g in ranked), len(other)))
        w("| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |")
        w("|---:|---:|---:|---|---|---|---|")
        for i, (name, g) in enumerate(ranked, 1):
            ex = examples(g)
            all_gaps.append((title, i, name, g, ex))
            if len(g["legal"]) + len(g["reject"]) < min_count:
                continue
            bd = breakdown(g["keys"])
            w("| %d | %d | %d | %s | %s | %s | %s%s |" % (
                i, len(g["legal"]), len(g["reject"]), md(name), top_clauses(g["legal"]),
                "<br>".join("`%s`" % r["path"] for r in ex), code_span(message_of(g)),
                "<br>merged: " + bd if bd else ""))
        tail = [(n, g) for n, g in ranked if len(g["legal"]) + len(g["reject"]) < min_count]
        if tail:
            w("\n%d more group(s) with fewer than %d fixtures each (%d legal fixtures in all): see `gaps.tsv`.\n"
              % (len(tail), min_count, sum(len(g["legal"]) for _, g in tail)))
        accepted = [r for r in sect if r["verdict"] == "fail" and r["got"] == "accepted"]
        w("\n**Illegal input accepted (%d fixtures): checks vamsc does not make.** Each is a rule of its own; by "
          "chapter, with the clauses cited:\n" % len(accepted))
        if accepted:
            w("| chapter | fixtures | clauses cited (fixtures) | two examples |")
            w("|---|---:|---|---|")
            by = collections.OrderedDict()
            for r in accepted:
                by.setdefault(chapter_of(r["path"]), []).append(r)
            for ch, rs in sorted(by.items(), key=lambda kv: (-len(kv[1]), kv[0])):
                rs.sort(key=lambda r: r["path"])
                ex = [rs[0], rs[len(rs) // 2]] if len(rs) > 1 else rs
                w("| %s | %d | %s | %s |" % (ch, len(rs), top_clauses(rs, 4), "<br>".join("`%s`" % r["path"] for r in ex)))
        w("")
    return "\n".join(out) + "\n", all_gaps


def write_gaps(path, all_gaps, rows):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("section\trank\tlegal\treject\tfeature\tclauses\texample1\texample2\tmessage\tmerged_diagnostics\n")
        for title, i, name, g, ex in all_gaps:
            keys = " || ".join("%d x %s" % (v, k) for k, v in g["keys"].most_common())
            f.write("\t".join([title, str(i), str(len(g["legal"])), str(len(g["reject"])), name, top_clauses(g["legal"]),
                               ex[0]["path"], ex[-1]["path"] if len(ex) > 1 else "", message_of(g), keys]) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("tsv", help="a run.py --tsv file")
    ap.add_argument("--update", metavar="README.md", help="replace the generated part of this file")
    ap.add_argument("--gaps", metavar="gaps.tsv", help="write every gap group here")
    ap.add_argument("--min-count", type=int, default=3, help="smallest group shown in the Markdown tables (default 3)")
    a = ap.parse_args()
    rows = read_tsv(a.tsv)
    text, all_gaps = report(rows, a.min_count)
    if a.gaps:
        write_gaps(a.gaps, all_gaps, rows)
    if a.update:
        with open(a.update, "r", encoding="utf-8") as f:
            doc = f.read()
        start, end = "<!-- generated:start -->", "<!-- generated:end -->"
        if start not in doc or end not in doc:
            sys.exit("report.py: %s has no %s ... %s markers" % (a.update, start, end))
        doc = doc[:doc.index(start) + len(start)] + "\n" + text + doc[doc.index(end):]
        with open(a.update, "w", encoding="utf-8", newline="\n") as f:
            f.write(doc)
    else:
        sys.stdout.write(text)


if __name__ == "__main__":
    main()
