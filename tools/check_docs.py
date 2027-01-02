#!/usr/bin/env python3
"""Checks that README.md, tests/README.md and docs/ are true: the files, options, names and diagnostics they
mention exist, links lead somewhere, and the console examples of the README print what they show.

    tools/check_docs.py [--vera build/vera]     (without it the examples are not run)

A console example is a block ```console: a line `$ command` is run in a scratch directory that sees docs/ and include/;
the lines under it must be lines of what it prints, in their order (it may print more).
"""
import argparse, functools, glob, os, re, subprocess, sys, tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CODE_DIRS = ("src", "include", "runtime", "tools", "tests", "unittests", "stdlib")
# (A file of the conformance suite is written `$SUITE/...`.) Options of other programs that the documents mention.
FOREIGN_OPTIONS = {"--binary", "--exclude-libs", "--gc-sections"}
# Names that are explained as examples or belong to other programs and standards.
FOREIGN_NAMES = {"read_verilog", "read_rtlil", "memory_dff", "pre_osdi", "begin_protected",
                 "k_stage"}
FILE = re.compile(r"^[\w.*{},/+-]+\.(?:cpp|h|c|py|sh|def|md|va|vams|v|tsv|txt|known|inc|a|dynlist)$")
NAME = re.compile(r"^(?:\w+::)*[A-Za-z_]\w*(?:\(\))?$")


def documents():
    files = subprocess.run(["git", "ls-files", "-co", "--exclude-standard", "README.md", "tests/README.md", "docs/*.md"],
                           cwd=ROOT, capture_output=True, text=True).stdout.split()
    return [f for f in files if not f.startswith("docs/diag/") and os.path.exists(os.path.join(ROOT, f))]


@functools.cache
def tree():
    """Every file of the source directories, and their text."""
    paths, text = [], []
    for top in CODE_DIRS + ("docs",):
        for d, _, names in os.walk(os.path.join(ROOT, top)):
            paths += [os.path.relpath(os.path.join(d, n), ROOT) for n in names]
    for p in paths + ["CMakeLists.txt", "check.sh", "build.sh"]:
        if p.endswith((".cpp", ".h", ".c", ".py", ".sh", ".def", ".txt", ".va", ".vams", ".v", ".known", ".inc")) and "bench/blocks" not in p:
            text.append(open(os.path.join(ROOT, p), errors="replace").read())
    return paths, "\n".join(text)


@functools.cache
def words():
    names = " ".join(p.rsplit("/", 1)[-1] for p in tree()[0])   # a test is mentioned by its name
    return set(re.findall(r"\w+", tree()[1] + names)) | set(re.findall(r"\w+", names.replace(".", " ")))


@functools.cache
def suite():
    """The conformance suite's files, which are not here; the baselines name them."""
    rows = "".join(open(os.path.join(ROOT, "docs/conformance", f)).read() for f in ("baseline.tsv", "suite.tsv")).split("\n")
    return "\n".join(r.split("\t", 1)[0] for r in rows)


def braces(pattern):
    m = re.search(r"\{([^{}]*,[^{}]*)\}", pattern)
    return [pattern] if not m else [q for part in m[1].split(",") for q in braces(pattern[:m.start()] + part + pattern[m.end():])]


def file_exists(name, document):
    for base in (ROOT, os.path.join(ROOT, os.path.dirname(document)), os.path.join(ROOT, "include/vams"), os.path.join(ROOT, "include/vams/defs")):
        if glob.glob(os.path.join(base, name)):
            return True
    if name.endswith(".a"):
        return re.search(r"add_(?:library|custom_target)\(%s\b" % re.sub(r"^lib|\.a$", "", os.path.basename(name)), tree()[1]) is not None
    pattern = re.escape(name).replace(r"\*", "[^/\n]*")
    if "conformance" in document and re.search(r"(^|/)%s$" % pattern, suite(), re.M):
        return True
    return any(re.search(r"(^|/)%s$" % pattern, p) for p in tree()[0])


def problems_of(document, options):
    text = open(os.path.join(ROOT, document)).read()
    found = []
    prose = re.sub(r"^```.*?^```", "", text, flags=re.S | re.M)
    for target in re.findall(r"\]\(([^)#\s]+)(?:#[^)]*)?\)", prose):
        if "://" not in target and not os.path.exists(os.path.join(ROOT, os.path.dirname(document), target)):
            found.append(f"link to `{target}`")
    headings = {re.sub(r"[^\w -]", "", h.lower()).strip().replace(" ", "-") for h in re.findall(r"^#+ (.*)$", text, re.M)}
    found += [f"link to #{a}" for a in re.findall(r"\]\(#([^)]+)\)", prose) if a not in headings]
    for option in sorted(set(re.findall(r"(?<![\w-])--[a-z][a-z0-9-]*", text))):
        if option not in options and option not in FOREIGN_OPTIONS:
            found.append(f"option `{option}`")
    for code in sorted(set(re.findall(r"\bVA\d{4}\b", text))):
        if not os.path.exists(os.path.join(ROOT, "docs/diag", code + ".md")):
            found.append(f"diagnostic {code}")
    for quoted in sorted(set(re.findall(r"`([^`\n]+)`", prose))):
        if FILE.match(quoted):
            if not all(file_exists(p, document) for p in braces(quoted)):
                found.append(f"file `{quoted}`")
        elif re.match(r"^(?:src|include|runtime|tools|tests|unittests|docs|stdlib)/[\w/.*-]*$", quoted):
            if not glob.glob(os.path.join(ROOT, quoted) + "*"):   # also a test without its extension
                found.append(f"path `{quoted}`")
        elif NAME.match(quoted) and (re.search(r"\w_\w|::|[a-z][A-Z]", quoted) or quoted.endswith("()")):
            name = quoted.removesuffix("()").split("::")[-1]
            if name.startswith("CONFORM_"):   # the environment that the suite's harness gives a program
                continue
            if name not in words() and name not in FOREIGN_NAMES and not (
                    "conformance" in document and re.search(r"%s(\.|$)|\b%s/" % (name, name), " ".join(tree()[0]) + suite(), re.M)):
                found.append(f"name `{quoted}`")
    return found


def known_options(vera):
    """What vera's help and the sources of our programs and scripts spell as an option."""
    options = set(re.findall(r"--[a-z][a-z0-9-]*", tree()[1]))
    if vera:
        options |= set(re.findall(r"--[a-z][a-z0-9-]*", subprocess.run([vera, "--help"], capture_output=True, text=True).stdout))
    return options


def run_examples(document, vera):
    """The console blocks of a document in one scratch directory, in their order."""
    found = []
    text = open(os.path.join(ROOT, document)).read()
    environment = dict(os.environ, PATH=os.path.dirname(os.path.abspath(vera)) + os.pathsep + os.environ["PATH"])
    with tempfile.TemporaryDirectory(prefix="vera-docs-") as scratch:
        for name in ("docs", "include"):
            os.symlink(os.path.join(ROOT, name), os.path.join(scratch, name))
        for block in re.findall(r"^```console\n(.*?)^```", text, re.S | re.M):
            for part in re.split(r"^\$ ", block, flags=re.M)[1:]:
                command, *expected = part.rstrip("\n").split("\n")
                ran = subprocess.run(["sh", "-c", command], cwd=scratch, env=environment, capture_output=True, text=True, timeout=300)
                lines = iter((ran.stdout + ran.stderr).split("\n"))
                missing = [e for e in expected if e not in lines]   # `in` takes the lines up to the one it finds
                if ran.returncode or missing:
                    found.append(f"example `{command}`: status {ran.returncode}, not printed: {missing[:1]}\n{(ran.stdout + ran.stderr)[:600]}")
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vera", help="the compiler: run the examples with it")
    args = ap.parse_args()
    options = known_options(args.vera)
    bad = 0
    checked = documents()
    for document in checked:
        problems = problems_of(document, options)
        if args.vera:
            problems += run_examples(document, args.vera)
        for p in problems:
            print(f"{document}: {p}" + ("" if p.startswith("example") else " does not exist"))
        bad += len(problems)
    print(f"{len(checked)} documents, {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
