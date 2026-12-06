#!/usr/bin/env python3
"""layout.py REPO --check | selftest | --final: the layout rules RL1-RL14 of
research/plan/transition.md section 3.3, over `git ls-files src lib build tests tools`.

A rule is a function (files, read) -> [violation]. A rule not true yet carries a
`pending <card>` line in PENDING: it must fail; a pending rule that passes fails the
run, so the card that makes it true deletes its line (that deletion is its red-first
test). RL2's path table is switch.md Appendix A's rows, verbatim (first match wins).
`--final` (D1) makes pending lines themselves an error. `selftest` plants each defect
in memory and names the rule that must catch it."""
import re, subprocess, sys, os, collections
from pathlib import Path

# ---- RL2: the path table (switch.md Appendix A, verbatim, plus the rows its tree lacked) ----
OLD = "old pipeline"
R = [
    # ---- lib ----
    (r"lib/TODO\.md", "merge", "docs/ARCHITECTURE.md", "C7", "C7", "its sections 2, 3, 11 as built; the rest goes (Q9)"),
    (r"lib/std/contract/gm(\.zig|/.*)", "delete", "", "C6c", "C6c", "Q7: Gompute is the device math (a contract change, its CHANGELOG line); moved with lib/contract at C5 (M3), deleted at C6c from lib/std/contract"),
    (r"lib/contract\.zig", "move", "lib/std/contract.zig", "C5", "C5", "installed path unchanged (share/vera/contract.zig)"),
    (r"lib/contract/(.*)", "move", r"lib/std/contract/\1", "C5", "C5", ""),
    (r"lib/osdi_dyn\.zig", "move", "lib/std/osdi.zig", "C5", "C5", ""),
    (r"lib/osdi_dyn/(.*)", "move", r"lib/std/osdi/\1", "C5", "C5", ""),
    (r"lib/(base|diag|frontend|kernels|sim)/.*", "delete", "", "C4", "C4", OLD),
    (r"lib/std/vams/(Ast|AstGen)/test\.zig", "move", r"tests/unit/vams_\1_tests.zig", "C3", "C3b", "Z5: public-API tests leave lib/ (and the embedded tree)"),
    (r"lib/std/vams/(Diag|Preprocessor|spice)/tests\.zig", "move", r"tests/unit/vams_\1_tests.zig", "C3", "C3b", "Z5"),
    (r"lib/std/sim/test\.zig", "move", "tests/unit/std_sim_tests.zig", "C3", "C3b", "Z5"),
    (r"lib/std/sim/mixed/test\.zig", "move", "tests/unit/std_sim_mixed_tests.zig", "C3", "C3b", "Z5"),
    (r"lib/vpi/.*", "keep", "", "", "", "plan-vpi's library (V0a-V10); C5 does not move it"),
    (r"lib/std/.*", "keep", "", "", "", ""),
    # ---- src, old ----
    (r"src/(analog|elab|ir|prove|zigbuild|cli)/.*", "delete", "", "C4", "C4", OLD),
    (r"src/vpi/.*", "delete", "", "C4", "C4", OLD + "; plan-vpi's lib/vpi + src/vpi_host.zig replace it at C2 (vpi_user.h, varargs.c are copied there by its V0a)"),
    (r"src/codegen/(device|digital|exe|verilog)/.*", "delete", "", "C4", "C4", OLD),
    (r"src/Compilation\.zig", "delete", "", "C4", "C4", OLD + " spine; src/next/Compilation.zig takes the path at C5"),
    (r"src/Compilation/.*", "delete", "", "C4", "C4", OLD),
    (r"src/main\.zig", "delete", "", "C4", "C4", OLD + " driver; unused from C2"),
    # ---- src, new ----
    (r"src/next/main\.zig", "move", "src/main.zig", "C5", "C5", ""),
    (r"src/next/cli/(args|Options|usage)\.zig", "merge", "src/main.zig", "C5", "C5", "Z1 (V1): a pure move, `vera --help` byte-equal"),
    (r"src/next/lsp\.zig", "move", "src/lsp.zig", "C5", "C5", ""),
    (r"src/next/lsp_diagnostics\.zig", "merge", "src/lsp.zig", "C5", "C5", "Z2 (V4)"),
    (r"src/next/Compilation\.zig", "move", "src/Compilation.zig", "C5", "C5", "module row `comp` becomes `vera`"),
    (r"src/next/Compilation/(frontend|backend|errors|air_passes)\.zig", "merge", "src/Compilation.zig", "C5", "C5", "Z3 (V2, V3)"),
    (r"src/next/Compilation/test\.zig", "move", "tests/unit/compilation_tests.zig", "C3", "C3b", "Z5"),
    (r"src/next/Compilation/(Config|libmap|legacy)\.zig", "move", r"src/Compilation/\1.zig", "C5", "C5", ""),
    (r"src/codegen/bench\.zig", "move", "src/codegen/exe.zig", "C5", "C5", "C4 freed the path"),
    (r"src/codegen/bench/test\.zig", "move", "tests/unit/codegen_exe_tests.zig", "C3", "C3b", "Z5"),
    (r"src/codegen/bench/(.*)", "move", r"src/codegen/exe/\1", "C5", "C5", ""),
    (r"src/codegen/digital_next\.zig", "move", "src/codegen/digital.zig", "C5", "C5", ""),
    (r"src/codegen/digital_next/(.*)", "move", r"src/codegen/digital/\1", "C5", "C5", ""),
    (r"src/codegen/test\.zig", "move", "tests/unit/codegen_tests.zig", "C3", "C3b", "Z5; the old file of that name is deleted first in C3"),
    (r"src/link/test\.zig", "move", "tests/unit/link_tests.zig", "C3", "C3b", "Z5"),
    (r"src/Sema/(test|lower_test|param_test|derive_test|digital_test)\.zig", "move", r"tests/unit/sema_\1s.zig", "C3", "C3b", "Z5"),
    (r"src/Sema/digital/sites_test\.zig", "move", "tests/unit/sema_sites_tests.zig", "C3", "C3b", "Z5; goes with sites/ if plan-digital's T8 removes the walk (vbackends Z4)"),
    (r"src/Sema/digital/sites(\.zig|/.*)", "keep", "", "", "", "plan-digital's T8 removes this walk when the RTLIL emitter owns its refusal sites (vbackends Z4); not a switch step"),
    (r"src/vpi_host\.zig", "keep", "", "", "", "plan-vpi's host"),
    (r"src/next/cli/global_cache\.zig", "merge", "src/main.zig", "C5", "C5", "Z1, with args/Options/usage"),
    (r"src/(Air|InternPool|Sema|Zcu|codegen|dynlib|link|sema|sema_root)\.zig", "keep", "", "", "", ""),
    (r"src/(Air|Sema|link)/.*", "keep", "", "", "", ""),
    (r"src/codegen/(behavioural|vpi)(\.zig|/.*)", "keep", "", "", "", "--emit-verilog over Air; the VPI tables"),
    (r"src/codegen/(zig|rtlil)(\.zig|/.*)", "keep", "", "", "", ""),
    (r"src/codegen/examples\.zig", "keep", "", "", "", "exported test support (AGENTS.md Layout)"),
    # ---- build ----
    (r"build/rewrite(_comp)?\.zig", "merge", "build/oracles.zig", "C6", "C6", "C1 drops the old-side rows; C6 moves the survivors"),
    (r"build/.*", "keep", "", "", "", ""),
    # ---- tests/differential ----
    (r"tests/differential/(parse|preprocess|diag|spice|astgen|sim|elab|lower)\.zig", "delete", "", "C1", "C1", "old-side oracle retired"),
    (r"tests/differential/lower/.*", "delete", "", "C1", "C1", "old-side oracle retired"),
    (r"tests/differential/(kernels_text|stages|settle)\.zig", "delete", "", "C1", "C1", "serve only the old side, its owners and its rulings"),
    (r"tests/differential/kernels/(math|scalar|state)\.zig", "delete", "", "C1", "C1", "old against new; P8b keeps the f128 and vector==scalar halves"),
    (r"tests/differential/air\.zig", "merge", "tests/oracles/air_ref.zig", "C1", "P8a", "P8a writes air_ref.zig (f128 + control models); C1 deletes this file"),
    (r"tests/differential/kernels\.zig", "merge", "tests/oracles/kernels_ref.zig", "C1", "P8b", "P8b writes kernels_ref.zig; C1 deletes this file"),
    (r"tests/differential/link\.zig", "merge", "tests/oracles/link_jobs.zig", "C1", "P8c", "P8c writes link_jobs.zig (1 job = N jobs); C1 deletes this file"),
    (r"tests/differential/(air_passes|native|float)\.xfail", "move", r"tests/oracles/\1.xfail", "C6", "C6", "a kept oracle keeps its list (float.xfail: R1's no-witness units)"),
    (r"tests/differential/(render|behavioural|clause)\.zig", "delete", "", "C1", "C1", "old against new; nothing independent to keep"),
    (r"tests/differential/.*\.(decls|certs)", "delete", "", "C1", "C1", "old-against-new lists"),
    (r"tests/differential/.*\.(xfail|rulings)", "delete", "", "C1", "C1", "empty at G0; rulings are summarized by clause in CHANGELOG first"),
    (r"tests/differential/(.*)", "move", r"tests/oracles/\1", "C6", "C6", "survivor; C1 edits out its old side where it has one"),
    # ---- tests/unit ----
    (r"tests/unit/(codegen|lower|proof|prove_oom|ssa|verilog|parser|preprocessor|diag|rtlil|sim_digital|digital|exe|vpi|zigbuild)_tests\.zig", "delete", "", "C3", "C3", "old modules' tests; P7 harvests their embedded sources first (vpi_tests: plan-vpi ports what its lib/vpi keeps)"),
    (r"tests/unit/contract_names\.zig", "delete", "", "C3", "C3", "every device is compiled by conformance and the hosts"),
    (r"tests/unit/.*", "keep", "", "", "", ""),
    # ---- tests/suite ----
    (r"tests/suite/Golden\.zig", "delete", "", "P5a", "P5a", "replaced by `zig build golden` (tests/differential/comp.zig)"),
    (r"tests/.*", "keep", "", "", "", ""),
    # ---- tools ----
    (r"tools/xfail_classes\.py", "delete", "", "C1", "C1", "classifies the differential lists C1 deletes"),
    (r"tools/gate\.sh", "delete", "", "C6", "C6", "the rewrite gate; every surviving oracle is in `test` or nightly"),
    (r"tools/.*", "keep", "", "", "", ""),
]
R = [(re.compile(p + r"\Z"), *rest) for p, *rest in R]

def classify(f):
    return next((r for r in R if r[0].match(f)), None)

# ---- RL12: stale names (switch.md Appendix A's second pass) ----
STALE = {
    "an old directory": r"(?<![\w/])(lib/(base|diag|frontend|kernels|sim)\b(?!\.)|src/(analog|elab|ir|prove|zigbuild|cli|vpi)\b|src/codegen/(device|verilog)\b)",
    "lib/contract, lib/osdi_dyn": r"(?<![\w/])lib/(contract|osdi_dyn)\b",
    "src/next, codegen/bench, digital_next": r"src/next\b|codegen/(bench|digital_next)\b|digital_next\b|codegen\.bench\b",
    "vera-next and its steps": r"vera-next|vera_next|conformance-next|vdev-next|vdev_next|test-vera-next|vera-verilog",
    "a diff-* step, tests/differential, build/rewrite*": r"\bdiff-(parse|pp|diag|air\b(?!-)|spice|astgen|sim|elab|lower|codegen|link|kernels|comp|digital-exe|digital-device|rtlil|native)|tests/differential|build/rewrite|\brewrite(_comp)?\.zig|tools/gate\.sh|xfail_classes",
    # R1's renames (transition.md §1.2): the old names of the steps that stay.
    "a step R1 renamed": r"\bdiff-(air-passes|float|format|vpi-value|render|behavioural)\b|\bcomp-check-race\b|-Dcomp-(filter|jobs|j1|memo|rebaseline)\b|-Dfloat-rebaseline\b|\b(comp|codegen|lower|elab)\.(xfail|rulings|decls)\b|float\.certs",
}
HISTORY = ("research/", "docs/rewrite/", "CHANGELOG.md", "TODO.md", "lib/TODO.md", "tools/switch_audit.py", "tools/layout.py")

def under(f, *prefixes): return f.startswith(prefixes)
def zig(files, *prefixes): return [f for f in files if f.endswith(".zig") and under(f, *prefixes)]
def code(text):
    """(line number, line) of a .zig file's code: not a comment, not an embedded `\\\\` string line."""
    return [(n, l) for n, l in enumerate(text.split("\n"), 1) if not l.lstrip().startswith(("//", "\\\\"))]

def grep(files, read, pat, prefixes, skip=()):
    rx = re.compile(pat); out = []
    for f in zig(files, *prefixes):
        if any(s in f for s in skip): continue
        for n, line in code(read(f)):
            if rx.search(line): out.append(f"{f}:{n}: {line.strip()[:100]}")
    return out

def rl1(files, read):
    seen = collections.defaultdict(list)
    for f in files: seen[f.lower()].append(f)
    return [" == ".join(v) for v in seen.values() if len(v) > 1]

def rl2(files, read):
    return [f for f in files if classify(f) is None]

def owner(f):
    """RL3's owner of a src file: its Air*, Sema*+Zcu+sema_root, codegen*, link* family, else its own name."""
    m = re.match(r"src/([A-Za-z_]+)", f)
    if not m: return None
    n = m.group(1)
    if n in ("Sema", "Zcu", "sema_root", "sema"): return "sema"
    return n if n in ("Air", "codegen", "link") else f.split("/")[1].removesuffix(".zig")

def rl3(files, read):
    have = set(files); out = []
    for f in zig(files, "src/"):
        o = owner(f)
        for m in re.finditer(r'@import\("([^"]+\.zig)"\)', "\n".join(l for _, l in code(read(f)))):
            t = os.path.normpath(os.path.join(os.path.dirname(f), m.group(1)))
            if t not in have: out.append(f"{f}: {m.group(1)} resolves to no tracked file")
            elif t.startswith("src/") and owner(t) != o and o in ("Air", "sema", "codegen", "link"):
                out.append(f"{f}: {m.group(1)} leaves owner {o} for {owner(t)}")
    return out

def rl4(files, read):
    ok = re.compile(r"sema\.(Zcu|digital\.(Lowered|Port|Vpi)|Sema\.(Analysis|Vpi|VpiAttr|Bind))\b")
    out = []
    for f in zig(files, "src/codegen/"):
        if re.search(r"(^|/)(test|tests|[a-z_]*_test)\.zig$", f): continue
        for n, line in code(read(f)):
            for m in re.finditer(r"\bsema\.[A-Za-z_.]+", line):
                if not ok.match(m.group(0)): out.append(f"{f}:{n}: {m.group(0)}")
    return out

def rl5(files, read):
    out = grep(files, read, r"Inst\.Payload\(|inline else => \|t\| .*Inst\.Tag|@hasDecl\(@TypeOf\(", ("src/", "lib/"))
    return [o for o in out if not o.startswith("lib/std/vams/Vir.zig")]

def rl6(files, read):
    return [o for o in grep(files, read, r"else => switch \(.*\.class\)", ("src/",)) if not o.startswith("src/Air.zig")]

def rl7(files, read):
    ok = ("lib/std/vams/", "src/Compilation.zig", "src/Air/Float", "src/vpi_host.zig", "src/Sema.zig")
    return [o for o in grep(files, read, r"failed\.append\(|Wip\.init\(", ("src/", "lib/")) if not o.startswith(ok)]

def rl8(files, read):
    return [o for o in grep(files, read, r"\bdedupe\b", ("src/", "lib/")) if "Diag/Wip.zig" not in o]

def rl9(files, read):
    return grep(files, read, r"Air\.(Setup|Float|Interval|Liveness|Verify)\.(analyze|check|init|dataInvariance|timepoint)", ("src/codegen/", "src/Sema"))

def rl10(files, read):
    return grep(files, read, r"not_built|notBuilt", ("src/", "lib/"))

def rl11(files, read):
    return [f for f in files if under(f, "src/", "lib/") and re.search(r"(^|/)(test|tests|[a-z_]+_test)\.zig$", f)]

def rl12(files, read):
    out = []
    for f in files:
        if f.endswith((".pdf", ".xfail", ".rulings", ".tsv", ".patch")) or f.startswith(HISTORY) or f in HISTORY: continue
        text = read(f)
        for name, pat in STALE.items():
            n = len(re.findall(pat, text))
            if n: out.append(f"{f}: {n} x {name}")
    return out

def rl13(files, read):
    t = "\n".join(read(f) for f in files if f.startswith("src/Sema/call_facts") or f.startswith("src/Air/call_facts"))
    return [] if "EnumArray" in t else ["call_facts.table is not an EnumArray"]

def rl14(files, read):
    return grep(files, read, r"\bTy\b", ("src/Sema",))

RULES = [  # (name, check, pending card or None)
    ("RL1", rl1, None), ("RL2", rl2, None), ("RL3", rl3, None),
    ("RL4", rl4, "AA2"), ("RL5", rl5, "AA5"), ("RL6", rl6, "AA9"), ("RL7", rl7, None), ("RL8", rl8, "AA4"),
    ("RL9", rl9, "AA3, AA9"), ("RL10", rl10, "AA12"), ("RL11", rl11, "M4"), ("RL12", rl12, "each wave; D1"),
    ("RL13", rl13, "AA78"), ("RL14", rl14, "Z7a"),
]

def run(files, read, final=False):
    bad = 0
    for name, fn, pending in RULES:
        v = fn(files, read)
        if pending and final: print(f"{name}: pending {pending} at --final"); bad += 1
        elif pending and not v: print(f"{name}: pending {pending} but it passes: delete its pending line"); bad += 1
        elif pending: print(f"{name}: pending {pending} ({len(v)} violations)")
        elif v:
            bad += 1; print(f"{name}: {len(v)} violations")
            for x in v[:20]: print("   ", x)
    return bad

def selftest():
    base = {"src/Air.zig": "", "src/Air/Float.zig": "", "src/codegen/zig/a.zig": "const x = 1;", "src/Sema.zig": "",
            "tools/x.py": "", "lib/std/a.zig": "", "build/a.zig": "", "tests/a.zig": ""}
    plants = {
        "RL1": ("a case twin", {"src/Sema.zig": "", "src/sema.zig": ""}),
        "RL2": ("an unmatched path", {"src/Strange.zig": ""}),
        "RL3": ("an import that leaves its owner", {"src/Air/Float.zig": '@import("../Sema.zig")'}),
        "RL4": ("sema.Sema.analyze under src/codegen/zig/", {"src/codegen/zig/a.zig": "_ = sema.Sema.analyze();"}),
        "RL11": ("a test.zig under src/", {"src/Air/test.zig": ""}),
    }
    fails = 0
    for name, fn, pending in RULES:
        if name not in plants: continue
        what, extra = plants[name]
        t = {**base, **extra}
        got = fn(list(t), t.__getitem__)
        print(f"selftest {name}: {what}: {'caught' if got else 'MISSED'}"); fails += not got
        clean = fn(list(base), base.__getitem__)
        print(f"selftest {name}: clean tree: {'clean' if not clean else 'FALSE POSITIVE'}"); fails += bool(clean)
    # a pending rule that passes fails the run
    rules = RULES[:]; RULES[:] = [("RLX", lambda f, r: [], "NOPE")]
    got = run(list(base), base.__getitem__); RULES[:] = rules
    print(f"selftest pending-passes: {'caught' if got else 'MISSED'}"); fails += not got
    return fails

if __name__ == "__main__":
    a = [x for x in sys.argv[1:]]
    if "selftest" in a: sys.exit(1 if selftest() else 0)
    repo = Path(a[0])
    files = [f for f in subprocess.run(["git", "-C", str(repo), "ls-files", "src", "lib", "build", "tests", "tools"],
             capture_output=True, text=True, check=True).stdout.split("\n") if f and not f.startswith("tests/conformance")]
    sys.exit(1 if run(files, lambda f: (repo / f).read_text(errors="replace"), "--final" in a) else 0)
