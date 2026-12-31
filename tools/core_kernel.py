#!/usr/bin/env python3
"""A kernel by shape (--emit=core --shape) held to the model it was made of: both in one library.

    tools/core_kernel.py LIBRARY.so MODEL KERNEL KERNEL.shape [--points 5000] [--cards 200] [--volts 1.2] [--seed 1] [--tolerance 1e-12]

On the shape's first card, then on random ones that `admit` takes: every current, charge and partial of the kernel against
`linearize` of the model, relative to the largest of its plane at that point; the reference's row and column are the others'
with a minus. Half of the points have ties (0, 0.35, 0.7, 1.2 V). A difference over the tolerance counts when it is over ten
times what the model itself moves by with one last place of the point and of the card (more than that the model does not say),
or the kernel by its own: a wrong formula is off without being noisy. The largest of those is told as "noise". It counts over 1e-18 A or S (a fused product keeps the rounding that the model's a*b - c loses at 0). Then by bits: each width, `mixed`, any part of a chunk and
`linearize_static` against width 1; `window` against limit, linearize and the way back to the iterate written out; `noise`, `limit`, `seed` and `accept` against the model's. The exit status is 1 when one
fails."""
import argparse
import ctypes as C
import math
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from core_compare import COLUMN, F64, U8, U64, Chunk, Library  # noqa: E402


def columns(values):
    """[[value per element] per column] as an array of columns, and what keeps it alive."""
    kept = [(F64 * len(v))(*v) for v in values]
    return (COLUMN * max(len(kept), 1))(*[C.cast(c, COLUMN) for c in kept]), kept


class Window(C.Structure):
    _fields_ = [("x", COLUMN), ("last", COLUMN), ("slot", C.POINTER(C.c_uint32)), ("seed", C.POINTER(C.c_uint32)), ("limited", C.POINTER(C.c_uint32)),
                ("cells", COLUMN), ("partials", C.POINTER(C.c_float)), ("rows", C.POINTER(C.c_uint32)), ("multiplier", COLUMN),
                ("card", C.POINTER(C.c_uint32)), ("tables", COLUMN)] + [(n, C.c_uint32) for n in (
                    "first_point", "first_cell", "first_partial", "instances", "lanes", "live", "slots")]


assert C.sizeof(Window) == 120


class Pair:
    def __init__(self, path, model, kernel, rng, volts):
        self.model, self.kernel = Library(path, model), Library(path, kernel)
        self.rng, self.volts, self.wrong, self.unsure, self.no_answer = rng, volts, 0, (0.0, ""), 0
        k = self.kernel
        k.entry("admit").restype = C.c_bool
        k.entry("example").restype = U8
        # A card with the kernel's table behind it, one word between them.
        self.card = (F64 * (self.model.at.words + 1 + k.at.words))()
        self.model.card = self.card
        self.whole = (F64 * max(self.model.prepared(), self.model.at.words))()  # the same card as the model itself reads it
        self.table = C.cast(C.byref(self.card, 8 * (self.model.at.words + 1)), COLUMN)
        self.outputs = [tuple(k.at.output[i]) for i in range(k.at.outputs)]
        self.stamps = [tuple(k.at.stamp[i]) for i in range(k.at.stamps)]
        self.fail_count = {}

    def fail(self, what, more=""):
        self.wrong += 1
        self.fail_count[what] = self.fail_count.get(what, 0) + 1
        if self.fail_count[what] <= 3:
            print(f"  WRONG {what} {more}")

    def merges(self):
        roots = (U8 * self.model.at.unknowns)()
        ground = self.model.entry("collapse")(self.card, roots)
        kept = [u for u in range(self.model.at.unknowns) if roots[u] == u and not ground >> u & 1]
        return [None if ground >> u & 1 or ground >> roots[u] & 1 else kept.index(roots[u]) for u in range(self.model.at.unknowns)], len(kept)

    def finish(self, settings, simulator, nudge=False):
        self.settings, self.simulator = settings, simulator
        self.model.entry("initialize")(self.card)
        for name, v in simulator:
            self.model.simulator(name, v)
        for name, v in settings:
            if nudge and v != int(v):
                v *= 1 + self.rng.choice((-1, 0, 1)) * 2.0**-52
            self.model.set(name, v)
        status = self.model.entry("finish")(self.card)
        if status == 0:
            self.settle()
        return status

    def settle(self):
        """The model's own copy of the card, prepared for its evaluations."""
        C.memmove(self.whole, self.card, 8 * self.model.at.words)
        if self.model.prepared() > self.model.at.words:
            self.model.entry("prepare")(self.whole)

    def points(self, count):
        n, rng, ties = self.kernel.at.unknowns, self.rng, (0.0, 0.35, 0.7, 1.2)
        x = [[rng.choice(ties) if p % 2 else rng.uniform(-self.volts, self.volts) for _ in range(n)] for p in range(count)]
        m = [rng.choice((1.0, 3.0, rng.uniform(0.1, 5.0))) for _ in range(count)]
        states = [[rng.uniform(-1, 1) for _ in range(self.kernel.at.states)] for _ in range(count)]
        return x, m, states

    def inputs(self, library, place, x, m, states):
        """The columns of either: unknowns, fields, states."""
        if library is self.kernel:
            u = [[p[k] for p in x] for k in range(library.at.unknowns)]
            s = [[v[k] for v in states] for k in range(library.at.states)]
        else:
            u = [[0.0 if place[k] is None else p[place[k]] for p in x] for k in range(library.at.unknowns)]
            s = [[library.at.state_defaults[k]] * len(x) for k in range(library.at.states)]
        return u + ([m] + [[0.0] * len(x)])[:library.at.fields] + s

    def run(self, library, entry, inputs, outputs, first=0, end=None, width=1, iterate=None, mixed=None):
        count = len(inputs[0]) if inputs else 1
        ins, a = columns(inputs)
        outs, made = columns([[7.0] * count for _ in range(outputs)])
        its, b = columns(iterate) if iterate else (None, None)
        chunk = Chunk(ins, outs, C.cast(self.whole if library is self.model else self.card, COLUMN), first, count if end is None else end, width, its and C.cast(its, C.c_void_p), None, mixed)
        flags = library.entry(entry)(C.byref(chunk)) if library.version == 14 else library.entry(entry)(C.byref(chunk)) and 0
        return [list(c) for c in made], flags

    def planes(self, library, place, out, e):
        """F, G, Q, C of one element by the kernel's unknowns."""
        at, parts = library.at, {}

        def add(kind, row, column, v):
            row = place[row] if place else row
            column = 0 if kind in "FQ" else place[column] if place else column
            if row is not None and column is not None:
                parts[kind, row, column] = parts.get((kind, row, column), 0.0) + v

        stamps = [tuple(at.stamp[i]) for i in range(at.stamps)]
        for i in range(at.outputs):
            plane, row, column = at.output[i]
            if plane < 2:
                add("FG"[plane], row, column, out[i][e])
            else:
                for site, into, minus in stamps:
                    if site == row:
                        add("QC"[plane - 2], into, column, -out[i][e] if minus else out[i][e])
        return parts

    def with_reference(self, parts):
        """What the simulator takes the reference's row and column to be."""
        at = self.kernel.at
        r, floats = at.reference, [u for u in range(at.unknowns) if at.floating >> u & 1]
        if r == 255:
            return parts
        parts = {k: v for k, v in parts.items() if k[0] == "Q" or k[1] != r}
        for kind in "GC":
            for row in {k[1] for k in parts if k[0] == kind}:
                own = [v for (d, i, u), v in parts.items() if d == kind and i == row and u in floats and u != r]
                if own:
                    parts[kind, row, r] = -sum(own)
        for kind in "FGC":
            for column in {k[2] for k in parts if k[0] == kind}:
                own = [v for (d, i, u), v in parts.items() if d == kind and u == column and i in floats and i != r]
                if own:
                    parts[kind, r, column] = -sum(own)
        return parts

    def compare(self, place, count, tolerance, worst, what):
        x, m, states = self.points(count)
        k, whole = self.kernel, self.model
        own = [s for s in range(k.at.states)]
        # The model starts from the kernel's states where they are the same in number.
        inputs = self.inputs(whole, place, x, m, states)
        if k.at.states == whole.at.states:
            for s in own:
                inputs[-k.at.states + s] = [v[s] for v in states]
        theirs, flags = self.run(whole, "linearize", inputs, whole.at.outputs)
        given = self.inputs(k, None, x, m, states)
        ours, mine = self.run(k, "linearize", given, k.at.outputs)
        if mine & 1 and not flags & 1:
            self.fail(f"{what}: flags", f"{mine} for the model's {flags}")
        masks = {"G": k.at.coupling[0:2], "C": k.at.coupling[2:4]}
        nudged, ours_nudged = [], []

        def noise(e, key):
            """How far the value moves with the last place of the unknowns and of the card: the model's, or the kernel's."""
            if not nudged:
                kept = bytes(self.card)
                for _ in range(8):
                    self.finish(self.settings, self.simulator, nudge=True)
                    y = [[v * (1 + self.rng.choice((-1, 1)) * 2.0**-52) for v in p] for p in x]
                    near = self.inputs(whole, place, y, m, states)
                    near[whole.at.unknowns:] = inputs[whole.at.unknowns:]
                    nudged.append(self.run(whole, "linearize", near, whole.at.outputs)[0])
                    if k.entry("admit")(self.card, self.table):
                        ours_nudged.append(self.run(k, "linearize", self.inputs(k, None, y, m, states), k.at.outputs)[0])
                C.memmove(self.card, kept, len(kept))
                self.settle()
            base = self.planes(whole, place, theirs, e).get(key, 0.0)
            own = self.with_reference(self.planes(k, None, ours, e)).get(key, 0.0)
            return (max(abs(self.planes(whole, place, near, e).get(key, 0.0) - base) for near in nudged),
                    max([abs(self.with_reference(self.planes(k, None, near, e)).get(key, 0.0) - own) for near in ours_nudged] + [0.0]))

        for e in range(count):
            if not all(math.isfinite(c[e]) for c in theirs):  # the model has no answer: the kernel must say so too
                if all(math.isfinite(c[e]) for c in ours):
                    self.no_answer += 1
                continue
            a, b = self.with_reference(self.planes(k, None, ours, e)), self.planes(whole, place, theirs, e)
            largest = {}
            for (kind, _, _), v in b.items():
                largest[kind] = max(largest.get(kind, 0.0), abs(v))
            for key in {**a, **b}:
                p, q = a.get(key, 0.0), b.get(key, 0.0)
                d = 0.0 if p == q or (not math.isfinite(p) and not math.isfinite(q)) else abs(p - q) / (largest.get(key[0], 0.0) or 1.0)
                if not d < math.inf:
                    d = math.inf
                if d > tolerance and d < math.inf:
                    if abs(p - q) <= (1e-18 if key[0] in "FG" else 0.0):
                        continue
                    model, own_ = noise(e, key)
                    if abs(p - q) <= 10 * max(model, own_):
                        if d > self.unsure[0]:
                            size = largest.get(key[0], 0.0) or 1.0
                            self.unsure = d, f"{d:.1e} (the model's {model / size:.1e}, the kernel's {own_ / size:.1e}: {what}, {key} at {x[e]})"
                        continue
                if d > worst.get(key[0], (-1.0,))[0]:
                    worst[key[0]] = d, what, e, key, p, q
                if d > tolerance:
                    self.fail(f"{what}: {key[0]}", f"point {e} {[round(v, 4) for v in x[e]]} row {key[1]} column {key[2]}: {p!r} for the model's {q!r}, {d:.1e}")
                if q and key[0] in masks and k.at.reference in key[1:]:
                    columns_, rows = masks[key[0]]
                    if (key[1] == k.at.reference and not columns_ >> key[2] & 1) or (key[2] == k.at.reference and not rows >> key[1] & 1):
                        self.fail(f"{what}: coupling of the reference", str(key))
        return given, ours, theirs

    def by_bits(self, given, ours, place):
        k, rng = self.kernel, self.rng
        count = min(len(given[0]), 603)
        given, ours = [c[:count] for c in given], [c[:count] for c in ours]
        same = lambda a, b: all(p == q or (p != p and q != q) for u, v in zip(a, b) for p, q in zip(u, v))
        mixed = C.create_string_buffer(8 * 4 * k.at.words + 32)
        base = (C.addressof(mixed) + 31) // 32 * 32
        lanes = C.cast(base, COLUMN)
        for w in range(k.at.words):
            for lane in range(4):
                lanes[4 * w + lane] = self.table[w]
        for width in (2, 4, 8):
            for entry, outputs in (("linearize", k.at.outputs), ("linearize_static", sum(o[0] < 2 for o in self.outputs))):
                first, end = rng.randrange(9), count - rng.randrange(9)
                out, _ = self.run(k, entry, given, outputs, first, end, width)
                if not same([c[first:end] for c in out], [c[first:end] for c in ours]):
                    self.fail(f"width {width} of {entry} has other bits")
                if any(v != 7.0 for c in out for v in c[:first] + c[end:]):
                    self.fail(f"width {width} of {entry} wrote outside its range")
        for some in (1, 2, 3, 4):
            for entry in ("linearize", "linearize_static"):
                out, _ = self.run(k, entry, given, k.at.outputs, 5, 5 + some, 4, mixed=base)
                n = k.at.outputs if entry == "linearize" else sum(o[0] < 2 for o in self.outputs)
                if not same([c[5:5 + some] for c in out[:n]], [c[5:5 + some] for c in ours]):
                    self.fail(f"mixed {entry} of {some} has other bits")
        # The way to an iterate, along the conductances.
        n, at = k.at.unknowns, k.at
        iterate = [[v + rng.uniform(-0.1, 0.1) for v in c] for c in given[:n]]
        out, _ = self.run(k, "linearize", given, at.outputs, 0, count, 4, iterate=iterate)
        alone, _ = self.run(k, "linearize", given, at.outputs, 0, count, 1, iterate=iterate)
        if not same(out, alone):
            self.fail("carried at width 4: other bits")
        rows = [o[1] for o in self.outputs if o[0] == 0]
        for e in range(0, count, 7):
            for i, row in enumerate(rows):
                f, size = [ours[i][e]], abs(ours[i][e])
                for j, (plane, r, c) in enumerate(self.outputs):
                    if plane == 1 and r == row:
                        step = iterate[c][e] - given[c][e]
                        if at.reference != 255 and at.floating >> c & 1:
                            step -= iterate[at.reference][e] - given[at.reference][e]
                        f.append(ours[j][e] * step)
                        size = max(size, abs(f[-1]))
                if abs(math.fsum(f) - alone[i][e]) > 1e-14 * size + 1e-300:
                    self.fail("carried", f"row {row}: {alone[i][e]!r} for {math.fsum(f)!r}")
        self.the_models_own(given, place, count)

    def window(self, instances=37, lanes=5, live=4, slots=7, expect=True):
        """A window of steps with everything apart: what `window` reads (the arrays by name) and, if asked, what each has to hold
        after it."""
        k, rng, at = self.kernel, self.rng, self.kernel.at
        n, words = at.unknowns, at.words
        kinds = [o[0] for o in self.outputs]
        cells, partials = [i for i, p in enumerate(kinds) if p in (0, 2)], [i for i, p in enumerate(kinds) if p in (1, 3)]
        first_point, first_cell, first_partial, nets = 3, 2, 1, 29
        value = lambda: rng.choice((0.0, 0.35, 0.7, 1.2, rng.uniform(-3, 3)))
        a = {
            "x": [value() for _ in range(nets * slots)],
            "last": [value() for _ in range((first_point + n * instances) * slots)],
            "slot": rng.sample(range(slots), lanes),
            "seed": [rng.choice((0xffffffff, rng.randrange(slots))) for _ in range(lanes)],
            "limited": [0] * lanes,
            "cells": [7.0] * ((first_cell + len(cells) * instances) * lanes),
            "partials": [7.0] * ((first_partial + len(partials) * instances) * lanes),
            "rows": [rng.randrange(nets) for _ in range(first_point + n * instances)],
            "multiplier": [rng.choice((1.0, 3.0)) for _ in range(instances)],
            "card": [rng.randrange(2) for _ in range(instances)],
            "tables": [self.table[w] for w in range(words)] * 2,
        }
        numbers = dict(first_point=first_point, first_cell=first_cell, first_partial=first_partial, instances=instances, lanes=lanes, live=live, slots=slots)
        after = {name: list(v) for name, v in a.items()}
        floats = lambda c: at.reference != 255 and at.floating >> c & 1
        for i in range(instances if expect else 0):
            for lane in range(live):
                own = [first_point + u * instances + i for u in range(n)]
                row = [a["rows"][p] * slots for p in own]
                now = [a["x"][r + a["slot"][lane]] for r in row]
                was = [a["last"][p * slots + a["slot"][lane]] if a["seed"][lane] == 0xffffffff else a["x"][r + a["seed"][lane]] for p, r in zip(own, row)]
                m = [[a["multiplier"][i]]]
                point = [c[0] for c in self.run(k, "limit", [[v] for v in now] + [[v] for v in was] + m, n)[0]] if at.limits else now
                out = [c[0] for c in self.run(k, "linearize", [[v] for v in point] + m, at.outputs)[0]]
                away = [p - q for p, q in zip(now, point)]
                sites = [r for p, r, c in self.outputs if p == 2]
                for j, (plane, r, c) in enumerate(self.outputs):
                    if plane in (1, 3):
                        to = [i_ for i_, o in enumerate(self.outputs) if o[0] == plane - 1 and o[1] == r][0]
                        out[to] += out[j] * (away[c] - away[at.reference] if floats(c) else away[c])
                if any(not (p == q or any(point[j] == now[j] and point[u] == now[j] + (now[u] - now[j]) for j in range(n))) for u, (p, q) in enumerate(zip(now, point))):
                    after["limited"][lane] = 1
                for p, v in zip(own, point):
                    after["last"][p * slots + a["slot"][lane]] = v
                for index, j in enumerate(cells):
                    after["cells"][(first_cell + index * instances + i) * lanes + lane] = out[j]
                for index, j in enumerate(partials):
                    after["partials"][(first_partial + index * instances + i) * lanes + lane] = C.c_float(out[j]).value
        return a, numbers, after

    KINDS = {"slot": C.c_uint32, "seed": C.c_uint32, "limited": C.c_uint32, "rows": C.c_uint32, "card": C.c_uint32, "partials": C.c_float}

    def by_window(self):
        a, numbers, after = self.window()
        arrays = {name: (self.KINDS.get(name, F64) * len(v))(*v) for name, v in a.items()}
        args = Window(**{name: C.cast(v, dict(Window._fields_)[name]) for name, v in arrays.items()}, **numbers)
        f = self.kernel.entry("window")
        f.restype = None
        for element in range(numbers["instances"] * numbers["lanes"] + 9):
            f(C.byref(args), C.c_size_t(element))
        for name, v in after.items():
            if not all(p == q or (p != p and q != q) for p, q in zip(arrays[name], v)):
                self.fail(f"window: `{name}`", next(f"{i}: {p!r} for {q!r}" for i, (p, q) in enumerate(zip(arrays[name], v)) if p != q))

    def the_models_own(self, given, place, count):
        k, whole, n, rng = self.kernel, self.model, self.kernel.at.unknowns, self.rng
        spread = lambda columns_: [[0.0] * count if p is None else columns_[p] for p in place]
        fields = given[n:n + k.at.fields]
        states = [[whole.at.state_defaults[s]] * count for s in range(whole.at.states)]
        if k.at.states == whole.at.states:
            states = given[n + k.at.fields:]
        a, _ = self.run(k, "noise", given, 2 * k.at.generators)
        b, _ = self.run(whole, "noise", spread(given[:n]) + fields + states, 2 * k.at.generators)
        if a != b and repr(a) != repr(b):
            self.fail("noise differs from the model's")
        old = [[v + rng.choice((0.0, rng.uniform(-3, 3))) for v in c] for c in given[:n]]
        if whole.at.limits:
            alone, _ = self.run(k, "limit", given[:n] + old + fields, n, 0, count, 1)
            for width in (1, 4, 8):
                a, one = self.run(k, "limit", given[:n] + old + fields, n, 0, count, width)
                if a != alone:
                    self.fail(f"limit at width {width}: other bits")
                b, two = self.run(whole, "limit", spread(given[:n]) + spread(old) + fields, whole.at.unknowns)
                expected = [list(c) for c in given[:n]]
                for u, p in enumerate(place):
                    for e in range(count if p is not None else 0):
                        if b[u][e] != given[p][e]:
                            expected[p][e] = b[u][e]
                far = [(p, q) for u, v in zip(a, expected) for p, q in zip(u, v) if abs(p - q) > 1e-14 * max(1.0, abs(q))]
                if far or (one ^ two) & 4:
                    self.fail(f"limit at width {width} differs from the model's", f"{far[:1]} flags {one} and {two}")
        a, _ = self.run(k, "seed", fields, n)
        b, _ = self.run(whole, "seed", fields, whole.at.unknowns)
        for u, p in enumerate(place):
            if p is not None and whole.at.seeds >> u & 1 and a[p] != b[u]:
                self.fail("seed differs from the model's")
        rows, full = (U64 * n)(), (U64 * whole.at.unknowns)()
        k.entry("dc_pattern")(self.card, rows), whole.entry("dc_pattern")(self.card, full)
        for plane, row, column in self.outputs:
            i = [j for j, o in enumerate(self.outputs) if o == (plane, row, column)][0]
            if plane == 1 and any(self.static[i]) and not rows[row] >> column & 1:
                self.fail("dc_pattern lacks", f"row {row} column {column}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("library"), ap.add_argument("model"), ap.add_argument("kernel")
    ap.add_argument("--points", type=int, default=5000), ap.add_argument("--cards", type=int, default=200)
    ap.add_argument("--card-points", type=int, default=60), ap.add_argument("--volts", type=float, default=1.2)
    ap.add_argument("--seed", type=int, default=1), ap.add_argument("--tolerance", type=float, default=1e-12)
    ap.add_argument("shape", help="the shape file"), ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    rng = random.Random(a.seed)
    pair = Pair(a.library, a.model, a.kernel, rng, a.volts)
    k = pair.kernel
    cards = read_shape(a.shape)
    pair.finish(*cards[0])
    own = bytes(pair.card)
    if k.entry("example")(pair.card) != 0 or bytes(pair.card) != own:
        print(f"{a.kernel}: `example` is not the shape's first card")
        return 1
    pair.settle()
    if not k.entry("admit")(pair.card, pair.table):
        print(f"{a.kernel}: the shape's own card is refused")
        return 1
    place, count = pair.merges()
    if count != k.at.unknowns:
        print(f"{a.kernel}: {k.at.unknowns} unknowns, and the card leaves {count}")
        return 1
    worst = {}
    given, ours, _ = pair.compare(place, a.points, a.tolerance, worst, "the shape's card")
    pair.static, _ = pair.run(k, "linearize_static", given, k.at.outputs)
    pair.by_bits(given, ours, place)
    if k.at.states == 0 and k.at.unknowns == k.at.terminals and k.at.fields == 1:
        pair.by_window()
    said = f"{a.kernel}: {a.points} points: " + ", ".join(f"{d} {w[0]:.1e}" for d, w in sorted(worst.items()))
    # Cards near the shape's: a few parameters scaled, or 0 or 1, and another temperature.
    if a.cards:
        taken, refused, others = 0, 0, {}
        for number in range(a.cards + len(cards)):
            settings, simulator = cards[number] if number < len(cards) else vary(rng, *rng.choice(cards))
            if pair.finish(settings, simulator) != 0:
                continue
            if not k.entry("admit")(pair.card, pair.table):
                refused += 1
                if number < len(cards):
                    pair.fail(f"card {number} of the shape is refused")
                continue
            taken += 1
            now, left = pair.merges()
            if (now, left) != (place, count):
                pair.fail("a card with other merges is taken")
                continue
            if a.verbose:
                print("card", number, sorted(set(settings) - set(cards[0][0]))[:12], [v for n, v in simulator if n == "$temperature"])
            pair.compare(place, a.card_points, a.tolerance, others, f"card {number}")
        said += f"; cards: {taken} taken, {refused} refused: " + ", ".join(f"{d} {w[0]:.1e}" for d, w in sorted(others.items()))
    said += f"; {pair.no_answer} points where only the model is not finite" if pair.no_answer else ""
    said += f"; noise {pair.unsure[1]}" if pair.unsure[0] else ""
    print(said + (f"; {pair.wrong} WRONG" if pair.wrong else "; ok"))
    return 1 if pair.wrong else 0


def read_shape(path):
    cards = []
    for line in open(path, encoding="utf-8"):
        words = line.split()
        if not words or words[0] in ("model", "kernel", "reference", "units", "flags") or words[0][0] == "#":
            continue
        if words[0] == "card":
            cards.append(([], []))
        elif words[0] == "p":
            cards[-1][0].append((words[1], float(words[2])))
        else:
            cards[-1][1].append(("$temperature" if words[0] == "temperature" else words[0], float(words[1])))
    return cards


def vary(rng, settings, simulator):
    changed = [(n, v * 10 ** rng.uniform(-0.3, 0.3) if v and rng.random() < 0.8 and v != int(v) else rng.choice((v, 0.0, 1.0, -1.0, 2.0))) if rng.random() < 0.05 else (n, v)
               for n, v in settings]
    return changed, [(n, rng.uniform(250, 400) if n == "$temperature" and rng.random() < 0.5 else v) for n, v in simulator]


if __name__ == "__main__":
    sys.exit(main())
