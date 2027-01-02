#!/usr/bin/env python3
"""Compares the declarations that stand in for LLVM's C headers (include/vams/backend/llvm_c.h) with the
headers of one version: every function's type and every enumerator's number.

    python3 tools/llvm_decls.py INCLUDE_DIR [INCLUDE_DIR...]     (the directories llvm-c/ and llvm/ are in)
    python3 tools/llvm_decls.py                                  only: is every name of LLVM that src/ uses declared there?

Writes one translation unit that has both, and compiles it (CXX, default c++). Exit status 1: they differ."""
import os
import re
import subprocess
import sys
import tempfile

HEADERS = ["Analysis", "BitReader", "BitWriter", "Core", "DebugInfo", "Error", "IRReader", "Support", "Target", "TargetMachine", "Transforms/PassBuilder"]


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    text = open(os.path.join(root, "include/vams/backend/llvm_c.h")).read()
    names = lambda s: set(re.findall(r"\bLLVM[A-Z]\w*", re.sub(r"//[^\n]*|\"(?:[^\"\\\n]|\\.)*\"", "", s)))
    missing = set()
    for dir, _, files in os.walk(os.path.join(root, "src")):
        for f in files:
            if f.endswith((".cpp", ".h")):
                missing |= names(open(os.path.join(dir, f)).read())
    missing = {n for n in missing if not re.search(r"\b%s\b" % n, text) and not n.startswith("LLVMInitialize")}   # those: declared by a macro
    if missing:   # a build without LLVM's headers fails
        print("not declared in include/vams/backend/llvm_c.h: " + ", ".join(sorted(missing)))
        return 1
    if len(sys.argv) < 2:
        return 0
    block = text[text.index('extern "C" {') + 12:text.rindex("}\n#endif")]
    block = re.sub(r"//[^\n]*", "", block)
    block = re.sub(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*$", "", block, flags=re.M)   # macros
    block = re.sub(r"^[ \t]*VAMS_\w+\([^\n]*\)[ \t]*;?[ \t]*$", "", block, flags=re.M)   # and their uses
    numbers = []
    for body, _ in re.findall(r"typedef enum\s*\{(.*?)\}\s*(\w+)\s*;", block, re.S):
        value = -1
        for item in filter(None, (e.strip() for e in body.split(","))):
            name, given = re.match(r"(\w+)\s*(?:=\s*(.+))?$", item, re.S).groups()
            value = int(given, 0) if given else value + 1
            numbers.append((name, value))
    block = re.sub(r"typedef enum\s*\{.*?\}\s*\w+\s*;", "", block, flags=re.S)
    functions = [f.strip() for f in block.split(";") if re.search(r"\bLLVM\w+\s*\(", f) and "typedef" not in f and "{" not in f]
    unit = ["#include <llvm-c/%s.h>" % h for h in HEADERS] + ['extern "C" {'] + [f + ";" for f in functions] + ["}"]
    unit += ['static_assert(int(%s) == %d, "%s");' % (n, v, n) for n, v in numbers]
    with tempfile.NamedTemporaryFile("w", suffix=".cpp") as f:
        f.write("\n".join(unit) + "\n")
        f.flush()
        includes = [a for d in sys.argv[1:] for a in ("-isystem", d)]
        r = subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-fsyntax-only", *includes, f.name], capture_output=True, text=True)
    print(r.stderr, end="")
    print("%d functions, %d enumerators: %s" % (len(functions), len(numbers), "the same" if r.returncode == 0 else "NOT the same"))
    return 1 if r.returncode else 0


if __name__ == "__main__":
    sys.exit(main())
