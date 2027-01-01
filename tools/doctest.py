#!/usr/bin/env python3
"""Runs every command that the user documentation shows, and fails where its output is no longer what the page says.

    tools/doctest.py --vera build/vera                 every docs/user/**/*.out
    tools/doctest.py --vera build/vera --update        writes them anew from what the commands print
    tools/doctest.py --vera build/vera FILE.out ...    only these

A transcript is a `.out` file beside the example that it runs, included into a page with `{{#include NAME.out}}`. A line `$ command` is run
by bash in a copy of the example's folder, with the folder of --vera first on PATH; the lines after it, up to the next one, are what it
prints on both streams, then `(exit N)` unless that is 0. So a page cannot show what the compiler does not print.
"""
import argparse, concurrent.futures, difflib, os, shutil, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DOCS = ROOT / "docs" / "user"


def render(path, vera):
    """What the commands of the transcript print now, in its own format."""
    out = []
    with tempfile.TemporaryDirectory(prefix="vera-doc-") as scratch:
        where = Path(scratch) / "examples"   # a folder may use the one beside it
        shutil.copytree(DOCS / "examples", where)
        cwd = where / path.parent.relative_to(DOCS / "examples")
        env = dict(os.environ, PATH=f"{vera.parent}{os.pathsep}{os.environ['PATH']}", VERA_CACHE_DIR=str(Path(scratch) / "cache"), LC_ALL="C.UTF-8")
        for cmd in [line[2:] for line in path.read_text().splitlines() if line.startswith("$ ")]:
            p = subprocess.run(["bash", "-c", cmd], cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
            text = p.stdout.decode("utf-8", "replace").rstrip("\n")
            out += [f"$ {cmd}"] + ([text] if text else []) + ([f"(exit {p.returncode})"] if p.returncode else [])
    return "\n".join(out) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--vera", type=Path, default=ROOT / "build" / "vera")
    ap.add_argument("--update", action="store_true", help="write each transcript from its commands")
    ap.add_argument("-j", type=int, default=os.cpu_count())
    ap.add_argument("files", nargs="*", type=Path)
    args = ap.parse_args()
    vera = args.vera.absolute()
    files = [f.resolve() for f in args.files] or sorted(DOCS.rglob("*.out"))
    included = "\n".join(p.read_text() for p in DOCS.rglob("*.md"))
    drifted = 0
    with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
        for f, got in zip(files, pool.map(lambda f: render(f, vera), files)):
            want, name = f.read_text(), f.relative_to(DOCS)
            if str(f.relative_to(DOCS / "examples")) not in included: print(f"UNUSED {name}: no page includes it")
            if got == want: continue
            drifted += 1
            print(f"{'wrote' if args.update else 'DRIFT'} {name}")
            if args.update: f.write_text(got)
            else: sys.stdout.writelines(difflib.unified_diff(want.splitlines(True), got.splitlines(True), "shown", "now"))
    print(f"{len(files)} transcripts, {drifted} {'written' if args.update else 'differ'}")
    return 1 if drifted and not args.update else 0


if __name__ == "__main__":
    sys.exit(main())
