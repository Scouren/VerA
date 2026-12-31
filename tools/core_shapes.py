#!/usr/bin/env python3
"""Shapes for the cards that no kernel takes (--emit=core --shape, docs/core.md).

    tools/core_shapes.py MODEL.va CARDS OUT --cc "zig cc" [--vera build/vera] [--reference s] [--least 1] [--shapes DIR]

CARDS has cards as a shape file does, each after a comment `# N devices` that says how many use it (else 1). The first card that
is left gives a shape of its own; what the `admit` of its kernel takes is served; and so on, the card with the most devices first.
OUT gets a file <model>_<n>.shape for each kernel. `--shapes`: a folder of shapes there are, whose kernels are asked first.
`--least`: no shape for fewer devices than this. The C compiler has to take LLVM IR (Zig's or clang)."""
import argparse
import ctypes as C
import os
import re
import shlex
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from core_compare import Library  # noqa: E402
from core_kernel import read_shape  # noqa: E402

TARGET = ["-O1", "-mcpu=x86_64_v3", "-Wno-override-module", "-shared", "-fPIC"]


def devices_of(path):
    """How many devices each card of the file has, in its order."""
    counts, told = [], 1
    for line in open(path, encoding="utf-8"):
        if m := re.match(r"#\s*(\d+) devices?\b", line):
            told = int(m[1])
        elif line.split()[:1] == ["card"]:
            counts.append(told)
            told = 1
    return counts


class Maker:
    def __init__(self, a, folder):
        self.a, self.folder = a, folder
        self.model = os.path.basename(a.source)[:-3]
        self.library = self.build(self.model, [f"--name={self.model}"], [])
        if self.library is None:
            sys.exit(self.why)
        self.at = Library(self.library, self.model)

    def build(self, name, options, beside):
        text, library = (os.path.join(self.folder, name + end) for end in (".ll", ".so"))
        for command in ([self.a.vera, "-w", "--color=never", "--emit=core", *options, "-o", text, self.a.source],
                        [*shlex.split(self.a.cc), *TARGET, "-o", library, text, *beside, "-lm"]):
            p = subprocess.run(command, capture_output=True, text=True)
            if p.returncode:
                self.why = (p.stderr.strip() or f"{command[0]}: exit status {p.returncode}").split("\n")[0]
                return None
        return library

    def card(self, settings, simulator):
        """The finished card, with room for a kernel's table; None: the model refuses it."""
        self.at.entry("initialize")(self.at.card)
        for name, value in simulator:
            self.at.simulator(name, value)
        for name, value in settings:
            if self.at.set(name, value):
                sys.exit(f"{self.a.cards}: {self.model} has no parameter `{name}`")
        if self.at.entry("finish")(self.at.card):
            return None
        room = (C.c_double * (self.at.at.words + 8192))()
        C.memmove(room, self.at.card, 8 * self.at.at.words)
        return room

    def kernel(self, name, shape):
        """The `admit` of the shape's kernel, and what a point costs; None: there is no kernel (self.why)."""
        library = self.build(name, [f"--shape={shape}"], [self.library])
        if library is None:
            return None
        lib = C.CDLL(library)
        admit = getattr(lib, f"vera_v14_{name}__admit")
        admit.restype = C.c_bool
        line = next(l for l in open(os.path.join(self.folder, name + ".ll"), encoding="utf-8") if l.startswith("; a point:"))
        table = 8 * (self.at.at.words + 1)
        return (lambda card: admit(card, C.byref(card, table))), int(line.split()[3])


def shape_text(model, name, reference, settings, simulator):
    lines = [f"model {model}", f"kernel {name}", f"reference {reference}", "flags", "", "card"]
    lines += [f"{'temperature' if n == '$temperature' else n} {v!r}" for n, v in simulator]
    return "\n".join(lines + [f"p {n} {v!r}" for n, v in settings]) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source"), ap.add_argument("cards"), ap.add_argument("out")
    ap.add_argument("--cc", required=True), ap.add_argument("--vera", default="build/vera")
    ap.add_argument("--reference", default="s"), ap.add_argument("--least", type=int, default=1), ap.add_argument("--shapes")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="vera-shapes-") as folder:
        maker = Maker(a, folder)
        cards = [(n, *c) for n, c in zip(devices_of(a.cards), read_shape(a.cards))]
        made = [maker.card(settings, simulator) for _, settings, simulator in cards]
        left = sorted((i for i, c in enumerate(made) if c is not None), key=lambda i: -cards[i][0])
        devices = lambda which: sum(cards[i][0] for i in which)
        everything = devices(left)
        print(f"{maker.model}: {len(cards)} cards, {len(cards) - len(left)} refused by the model, {everything} devices")
        if a.shapes:
            for file in sorted(os.listdir(a.shapes)):
                head = open(os.path.join(a.shapes, file), encoding="utf-8").read().split() if file.endswith(".shape") else []
                if head[:2] == ["model", maker.model] and (there := maker.kernel(head[3], os.path.join(a.shapes, file))):
                    taken = [i for i in left if there[0](made[i])]
                    left = [i for i in left if i not in taken]
                    if taken:
                        print(f"  {head[3]} is there: {len(taken)} cards, {devices(taken)} devices")
        number = served = 0
        while left and cards[left[0]][0] >= a.least:
            name = f"{maker.model}_{number}"
            path = os.path.join(a.out, name + ".shape")
            with open(path, "w", encoding="utf-8") as f:
                f.write(shape_text(maker.model, name, a.reference, *cards[left[0]][1:]))
            new = maker.kernel(name, path)
            taken = [i for i in left if new[0](made[i])] if new else []
            if left[0] not in taken:
                print(f"  no kernel for a card of {cards[left[0]][0]} devices: {maker.why if not new else 'it refuses its own card'}")
                os.remove(path)
                left.pop(0)
                continue
            left, served = [i for i in left if i not in taken], served + devices(taken)
            print(f"  {name}: {len(taken)} cards, {devices(taken)} devices, {new[1]} operations a point; left {len(left)} cards, {devices(left)} devices", flush=True)
            number += 1
        print(f"{maker.model}: {number} new shapes, for {served} of {everything} devices")


if __name__ == "__main__":
    main()
