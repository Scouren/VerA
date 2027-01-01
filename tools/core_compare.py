#!/usr/bin/env python3
"""Two device libraries of one model (--emit=core, or VerA 0.23's of interface version 13), compared on random cards and points.

    tools/core_compare.py MODEL.va OURS.so THEIRS.so [--cards 200] [--points 20] [--seed 1] [--tolerance 1e-12]

Both get the same parameters, temperature, multiplier and point. Compared: whether `set` or
`finish` refuses a card, what it collapses, the current and charge of every row, every partial, the currents carried to another point, the noise,
the limited point and the start of a cold one, along a line of accepted points. Unknowns are matched by their order, so the
two must have the same. Rows and columns that a card merges are added up first. Prints the largest difference of each
kind, relative to the larger of the two values (not of those 15 decades below the largest of the point); the exit status is 1 when one is over the tolerance."""
import argparse
import ctypes as C
import math
import random
import re
import sys

U8, U16, U32, U64, F64, P = C.c_uint8, C.c_uint16, C.c_uint32, C.c_uint64, C.c_double, C.c_void_p
COLUMN = C.POINTER(F64)


class Layout(C.Structure):  # what versions 13 to 15 have in common: the names of the unknowns and what 15 waits for stand behind it
    _fields_ = [("version", U32), ("layout_bytes", U32), ("chunk_bytes", U32), ("name", C.c_char_p), ("unknowns", U8), ("terminals", U8),
                ("rows", U8), ("sites", U8), ("fields", U8), ("generators", U8), ("omitted_count", U8), ("limits", C.c_bool),
                ("copies", C.c_bool), ("constant", C.c_bool), ("reference", U8), ("return_row", U8), ("floating", U64), ("coupling", U64 * 4),
                ("flows", U64), ("seeds", U64), ("words", U32), ("states", U32), ("bounding", U8 * 3), ("remembers", U8), ("outputs", U32), ("stamps", U32), ("prepared", U32),
                ("output", C.POINTER(U8 * 3)), ("stamp", C.POINTER(U8 * 3)), ("generator", P), ("omitted", P),
                ("field_defaults", COLUMN), ("field_names", P), ("state_defaults", COLUMN)]


class Generator(C.Structure):
    _fields_ = [("name", C.c_char_p), ("row", U8), ("back", U8), ("kind", U8), ("first", U8)]


class Chunk(C.Structure):
    _fields_ = [("inputs", C.POINTER(COLUMN)), ("outputs", C.POINTER(COLUMN)), ("card", COLUMN), ("first", C.c_size_t),
                ("end", C.c_size_t), ("width", U32), ("iterate", P), ("places", P), ("mixed", P)]


assert C.sizeof(Layout) == 176 and C.sizeof(Chunk) == 72


class Library:
    def __init__(self, path, model):
        self.path, lib = path, C.CDLL(path)
        for self.version in (15, 14, 13):
            if hasattr(lib, f"vera_v{self.version}_{model}__layout"):
                break
        self.lib, self.symbol = lib, lambda name: f"vera_v{self.version}_{model}__{name}"
        self.entry = lambda name: getattr(lib, self.symbol(name))
        self.at = Layout.in_dll(lib, f"vera_v{self.version}_{model}__layout")
        self.card = (F64 * max(self.at.words, self.prepared(), 1))()
        self.seen = set()  # the outputs that were not 0 somewhere
        for name in ("set", "value", "finish", "instance", "set_simparam"):
            if hasattr(lib, f"vera_v{self.version}_{model}__{name}"):  # (a kernel has no cards of its own)
                self.entry(name).restype = U8
        if hasattr(lib, f"vera_v{self.version}_{model}__collapse"):
            self.entry("collapse").restype = U64
        self.generators = [Generator.from_address(self.at.generator + k * C.sizeof(Generator)) for k in range(self.at.generators)]

    def prepared(self):
        """The words of a card after `prepare`: what a whole model needs from version 14 on; VerA 0.23's cards have no such part."""
        return self.at.prepared if self.version >= 14 and hasattr(self.lib, self.symbol("prepare")) else self.at.words

    def finish(self, card=None):
        """`finish`, then `prepare` where there is one: the status."""
        status = self.entry("finish")(card or self.card)
        if status == 0 and self.prepared() > self.at.words:
            self.entry("prepare")(card or self.card)
        return status

    def set(self, name, value):
        return self.entry("set")(self.card, name.encode(), C.c_size_t(len(name)), F64(value))

    def fields(self, m):
        """The instance's fields: its multiplier, and what the others are before anybody says otherwise (the time 0, `$static` 1)."""
        return [m] + [self.at.field_defaults[k] for k in range(1, self.at.fields)]

    def simulator(self, name, value):
        if self.version == 13:
            return self.set(name if name[0] == "$" else "$" + name, value)
        else:
            return self.entry("set_simparam")(self.card, name.encode(), C.c_size_t(len(name)), F64(value))

    def collapse(self):
        roots = (U8 * self.at.unknowns)()
        ground = self.entry("collapse")(self.card, roots)
        return [None if ground >> k & 1 else r for k, r in enumerate(roots)]

    def run(self, entry, values, outputs, iterate=None, places=None):
        """The outputs of one element, the second of three: the others must stay as they are."""
        element = 1
        inputs = [(F64 * 3)(math.nan, v, math.nan) for v in values]
        columns = [(F64 * 3)(7.0, 7.0, 7.0) for _ in range(outputs)]
        ins = (COLUMN * max(len(inputs), 1))(*[C.cast(c, COLUMN) for c in inputs])
        outs = (COLUMN * max(outputs, 1))(*[C.cast(c, COLUMN) for c in columns])
        there = [(F64 * 3)(math.nan, v, math.nan) for v in iterate or []]
        theres = (COLUMN * max(len(there), 1))(*[C.cast(c, COLUMN) for c in there])
        place = (U16 * max(len(places or []), 1))(*places or [])
        chunk = Chunk(ins, outs, self.card, element, element + 1, 1, C.cast(theres, P) if iterate else None,
                      C.cast(place, P) if places else None, None)
        flags = self.entry(entry)(C.byref(chunk))
        assert all(c[0] == 7.0 and c[2] == 7.0 for c in columns), f"{self.path}: {entry} wrote outside its range"
        return [c[1] for c in columns], flags

    def start(self):
        self.state = [self.at.state_defaults[k] for k in range(self.at.states)]

    def limited(self, x, before, m):
        """The nets of the point `limit` makes of x, and those where a cold start begins."""
        nets = self.nets
        point = self.run("limit", x + before + self.fields(m), self.at.unknowns)[0] if self.at.limits else x
        start = self.run("seed", self.fields(m), self.at.unknowns)[0] if self.at.seeds else []
        return {**{("L", u, 0): v for u, v in enumerate(point[:nets])},
                **{("S", u, 0): v for u, v in enumerate(start[:nets]) if self.at.seeds >> u & 1 and v}}

    def accept(self, x, m):
        self.state, _ = self.run("accept", x + self.fields(m) + self.state, self.at.states)

    def check_places(self, values, out):
        """Outputs that share a column are added in it, and the first ones of the columns come in order."""
        order, places = [], []
        for k in range(self.at.outputs):
            column = k // 2 if k % 3 else k
            if column not in order:
                order.append(column)
            places.append(order.index(column))
        sums, _ = self.run("linearize", values, len(order), places=places)
        want = [None] * len(order)
        for k, place in enumerate(places):
            want[place] = out[k] if want[place] is None else want[place] + out[k]
        assert all(a == b or a != a and b != b for a, b in zip(sums, want)), f"{self.path}: outputs in shared columns"

    def device(self, x, m, roots, iterate):
        """F, Q by row; G, C by row and column, after the merges of the card. H: F carried to the iterate."""
        at = self.at
        values = x + self.fields(m) + self.state
        out, _ = self.run("linearize", values, at.outputs)
        static, _ = self.run("linearize_static", values, at.outputs)
        carried, _ = self.run("linearize", values, at.outputs, iterate=iterate)
        self.check_places(values, out)
        stamps = [tuple(at.stamp[k]) for k in range(at.stamps)]
        parts = {}

        def add(kind, row, column, v):
            row = roots[row]
            column = roots[column] if kind in "GC" else 0
            if row is not None and column is not None:
                parts[kind, row, column] = parts.get((kind, row, column), 0.0) + v

        for k in range(at.outputs):
            plane, row, column = at.output[k]
            if out[k] != 0.0:
                self.seen.add(k)
            if plane < 2:
                assert static[k] == out[k] or out[k] != out[k], f"{self.path}: linearize_static differs at output {k}"
                add("FG"[plane], row, column, out[k])
                if plane == 0:
                    add("H", row, 0, carried[k])
            else:
                for site, into, minus in stamps:
                    if site == row:
                        add("QC"[plane - 2], into, column, -out[k] if minus else out[k])
        return parts

    def reduced(self, x, m, roots, iterate):
        """`device` and `noise` without the flows whose own equation gives them, `a I + f(V) + ddt q(V) = 0`: one device has an
        unknown for a branch's flow where the other adds the branch's current to its nodes. The point is one where they hold."""
        x = list(x)
        flows = [u for u in range(self.nets, self.at.unknowns) if roots[u] == u]
        for _ in range(3 if flows else 1):
            parts = self.device(x, m, roots, iterate)
            gone, rows = [], {}
            for key, v in parts.items():
                rows.setdefault((key[0], key[1]), {})[key[2]] = v
            step = {}
            for u in flows:  # one after the other, from the rows that the ones before have changed
                a = rows.get(("G", u), {}).get(u, 0.0)
                if a == 0.0 or rows.get(("C", u), {}).get(u):
                    continue
                gone.append(u)
                for row in range(self.at.unknowns):
                    g = rows.get(("G", row), {}).get(u, 0.0)
                    if row == u or g == 0.0:
                        continue
                    for kind in "FGQC":
                        to = rows.setdefault((kind, row), {})
                        for column, v in rows.get((kind, u), {}).items():
                            to[column] = to.get(column, 0.0) - g / a * v
                step[u] = rows.get(("F", u), {}).get(0, 0.0) / a
            for u in reversed(gone):  # what is left of the later ones in its row
                step[u] -= sum(rows[("G", u)].get(w, 0.0) / rows[("G", u)][u] * step[w] for w in gone if w != u and w > u)
            for u in gone:
                x[u] -= step[u]
        kept = {(kind, row, column): v for (kind, row), entries in rows.items() for column, v in entries.items()
                if row not in gone and (kind not in "GC" or column not in gone) and (kind != "H" or not gone)}
        return {**kept, **self.noise(x, m, roots, {u: parts for u in gone})}, x

    def noise(self, x, m, roots, gone={}):
        at, n, total = self.at, self.at.generators, {}
        out, _ = self.run("noise", x + self.fields(m) + self.state, 2 * n)
        for g, density, exponent in zip(self.generators, out, out[n:]):
            row, back = roots[g.row], None if g.back == 255 else roots[g.back]
            if row in gone:  # in the equation of a flow: a current between the branch's nodes
                parts = gone[row]
                density /= (parts["G", row, row] / m) ** 2
                ends = [w for w in range(at.unknowns) if w not in gone and parts.get(("G", w, row))]
                row, back = (ends + [None, None])[:2]
            if row == back:
                continue
            key = (g.kind, exponent if density else 0.0, *sorted((-1 if row is None else row, -1 if back is None else back)))
            total[("N", *key)] = total.get(("N", *key), 0.0) + abs(density)
        return {k: v for k, v in total.items() if v}


def joined(first, second):
    """The groups of nets that two devices make together, each by its lowest net; None: at ground."""
    up = list(range(len(first) + 1))  # the last: ground

    def root(k):
        while up[k] != k:
            k = up[k]
        return k

    for groups in (first, second):
        for k, r in enumerate(groups):
            a, b = root(k), root(len(first) if r is None else r)
            up[a if b == len(first) or b < a and a != len(first) else b] = b if b == len(first) or b < a and a != len(first) else a
    return [None if root(k) == len(first) else root(k) for k in range(len(first))]


def source(path):
    """The text of a source, or of `vera --dump=pp` of one: a token a line, with the macros it comes from behind it."""
    text = open(path, encoding="utf-8", errors="replace").read()
    tokens = re.findall(r"^\w+ `(.*?)`(?:  <- .*)?$", text, flags=re.M)
    if len(tokens) > text.count("\n") / 2:
        return " ".join(tokens)
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", text, flags=re.S)


def parameters(path):
    text = source(path)
    out = []
    for kind, name, rest in re.findall(r"\bparameter\s+(real|integer)\s+(\w+)\s*=\s*([^;]*);", text):
        default = re.match(r"\s*([-+]?\s*[0-9.][-+0-9.eE]*)", rest)
        try:
            out.append((name, kind, float(default.group(1).replace(" ", "")) if default else 0.0))
        except ValueError:
            out.append((name, kind, 0.0))
    return out


def differs(a, b):
    if a == b or (a != a and b != b):
        return 0.0
    if a != a or b != b or math.isinf(a) or math.isinf(b):
        return math.inf
    return abs(a - b) / max(abs(a), abs(b))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source"), ap.add_argument("libraries", nargs=2)
    ap.add_argument("--parameters", help="the preprocessed source (vera --dump=pp), where macros declare them")
    ap.add_argument("--model"), ap.add_argument("--cards", type=int, default=200), ap.add_argument("--points", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1), ap.add_argument("--idle", action="store_true", help="name the outputs that were 0 for all cards and points"), ap.add_argument("--tolerance", type=float, default=1e-12)
    ap.add_argument("--changed", type=float, help="parameters that a card sets, on average (default: half of them)")
    ap.add_argument("--decades", type=float, default=1.0, help="how far a value goes from its default")
    ap.add_argument("--volts", type=float, default=2.0), ap.add_argument("--verbose", action="store_true")
    a = ap.parse_args()
    model = a.model or re.sub(r".*/|\.va$", "", a.source)
    pair = [Library(path, model) for path in a.libraries]
    rng, names = random.Random(a.seed), parameters(a.parameters or a.source)
    if not names:
        print(f"{model}: no parameter found in the source: its cards are all the default one")
    nets = [lib.at.unknowns - lib.at.flows.bit_count() for lib in pair]
    n = min(nets)  # (an unknown of an operator counts as a net's in one, as a flow in the other)
    wrong = 0
    for lib in pair:
        lib.nets = n
        lib.entry("initialize")(lib.card)
    # What else the source asks the simulator, where both have it: a number each, to tell them apart.
    text = source(a.parameters or a.source)
    asked = sorted(set(re.findall(r'\$simparam\b[^"]{0,200}"(\w+)"', text)) - {"gmin", "tnom", "iteration"})
    asked = [name for name in asked if not any([lib.simulator(name, 1.0) for lib in pair])]
    for what in ("unknowns", "terminals", "flows", "constant", "states"):
        ours, theirs = (getattr(lib.at, what) for lib in pair)
        if ours != theirs:
            print(f"{model}: {what}: {ours} and {theirs}")
    if pair[0].at.terminals != pair[1].at.terminals:
        return 1
    worst, refused, merged, others = {}, 0, 0, 0
    for card in range(a.cards):
        settings = []
        for name, kind, default in names:
            if card and rng.random() < (0.5 if a.changed is None else a.changed / len(names)):
                value = default * 10 ** rng.uniform(-a.decades, a.decades) if default and rng.random() < 0.9 else rng.choice([0.0, 1.0, rng.uniform(-1, 1)])
                settings.append((name, float(round(value)) if kind == "integer" else value))
        simulator = [("$temperature", rng.uniform(250, 400)), ("tnom", rng.uniform(0, 50)), ("gmin", 10 ** rng.uniform(-15, -9))] if card else []
        simulator += [(name, 10 ** rng.uniform(-2, 1)) for name in asked if card]
        answers = []
        for lib in pair:
            lib.entry("initialize")(lib.card)
            for name, value in simulator:
                lib.simulator(name, value)
            said = [lib.set(name.upper() if card % 2 else name, value) for name, value in settings]
            status = lib.finish()
            if status == 0:
                before = bytes(lib.card)
                assert lib.finish() == 0 and bytes(lib.card) == before, f"{lib.path}: finished again, another card"
            answers.append((any(said) or status != 0, lib.collapse() if status == 0 else None))
        # (which net stands for a group is a matter of taste: the groups are the same)
        groups = [None if roots is None else [None if r is None else roots.index(r) for r in roots[:n]] for _, roots in answers]
        apart = None not in groups and groups[0] != groups[1]  # one merges what the other keeps: at points that suit both
        if apart:
            others += 1
            groups = [joined(*groups)] * 2
        if answers[0][0] != answers[1][0]:
            print(f"{model}: card {card} {settings}: {answers[0]} and {answers[1]}")
            wrong += 1
            continue
        if answers[0][0]:
            refused += 1
            continue
        merged += groups[0] != list(range(n))
        for lib in pair:
            lib.start()
        for point in range(a.points):
            free = [0.0 if point == 0 else rng.uniform(-a.volts, a.volts) for _ in range(n)]
            x = [0.0 if r is None else free[r] for r in groups[0]]
            m = rng.choice([1.0, 3.0, rng.uniform(0.1, 5)])
            iterate = [v + rng.uniform(-0.1, 0.1) for v in x]
            sides = []
            for lib, (_, roots) in zip(pair, answers):
                if apart:
                    roots = groups[0] + roots[n:]
                rest = [0.0] * (lib.at.unknowns - n)
                parts, at = lib.reduced(x + rest, m, roots, iterate + rest)
                # rows and columns by their group, so that both have the same names
                name = lambda u: groups[0][u] if u is not None and 0 <= u < n else u
                before = [0.0 if r is None else -2 * a.volts + 4 * a.volts * random.Random(f"{card} {point} {r}").random() for r in groups[0]]
                if apart:  # (what is left of the flows through the merged ones is the one's own)
                    parts = {k: v for k, v in parts.items() if k[0] == "N" or k[1] < n and (k[0] not in "GC" or k[2] < n)}
                far = [3 * v for v in x]
                parts.update(lib.limited(far + rest, before + rest, m))
                sides.append({(k[0], name(k[1]), name(k[2]) if k[0] in "GC" else k[2]) if k[0] not in "NLS" else k: v for k, v in parts.items()})
                lib.accept(at, m)
            largest = {}
            for side in sides:
                for key, v in side.items():
                    largest[key[0]] = max(largest.get(key[0], 0.0), abs(v))
            for key in {**sides[0], **sides[1]}:
                ours, theirs = (side.get(key, 0.0) for side in sides)
                if max(abs(ours), abs(theirs)) < 1e-15 * largest[key[0]]:
                    continue  # the rounding of the others
                d = differs(ours, theirs)
                if d > worst.get(key[0], (-1.0,))[0]:
                    worst[key[0]] = d, card, point, key, ours, theirs
                if a.verbose and d > a.tolerance:
                    print(f"  card {card} point {point} {key}: {ours!r} {theirs!r}")
    print(f"{model}: {a.cards} cards ({refused} refused by both, {merged} with merged unknowns, {others} merged otherwise by the other), {a.points} points each: " +
          ", ".join(f"{kind} {w[0]:.1e}" for kind, w in sorted(worst.items())))
    # A partial that no card and no point makes other than 0 costs every circuit a place in its matrix.
    for lib, whose in zip(pair, ("first", "second")) if a.idle else ():
        idle = [tuple(lib.at.output[k]) for k in range(lib.at.outputs) if k not in lib.seen]
        if idle:
            print(f"  0 everywhere in the {whose}: " + " ".join(f"{'fgqc'[p]}({r},{c})" for p, r, c in idle))
    for kind, w in sorted(worst.items()):
        if w[0] > a.tolerance:
            print(f"  {kind}: card {w[1]}, point {w[2]}, {w[3][1:]}: {w[4]!r} and {w[5]!r}")
            wrong += 1
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
