"""RTLIL read back: a strict parser, the rules of the cells, and an evaluator.

Written from the documented format and cell library of Yosys, not from its code, and
independent of the emitter (src/rtlil/): what this file accepts and computes is a second
opinion. Used by tools/rtlil_check.py.

    design = parse(text)          # Design; raises Bad with a line number
    problems = check(design)      # [] when every rule holds
    sim = Sim(design, top, four=False, fill=0)
    sim.step({"clk": 1}); sim.read("q")

A signal is a list of chunks, least significant first: (wire, lo, width) or (None, bits)
with one character 0 1 x z per bit, least significant first.
"""
import re


class Bad(Exception):
    pass


class Wire:
    __slots__ = ("name", "width", "dir", "port", "offset", "upto", "signed", "attrs", "line")


class Cell:
    __slots__ = ("type", "name", "params", "conns", "attrs", "line")


class Module:
    def __init__(self, name, attrs, line):
        self.name, self.attrs, self.line = name, attrs, line
        self.params, self.wires, self.memories, self.cells, self.connects = {}, {}, {}, {}, []

    def ports(self):
        return sorted((w for w in self.wires.values() if w.dir), key=lambda w: w.port)


class Design:
    def __init__(self):
        self.modules, self.autoidx = {}, None

    def top(self):
        tops = [m.name for m in self.modules.values() if m.attrs.get("\\top")]
        if len(tops) != 1:
            raise Bad(f"{len(tops)} modules have the attribute `top`")
        return tops[0]


# ---- text -> Design ------------------------------------------------------------------------
TOKEN = re.compile(r'"(?:[^"\\]|\\.)*"|[\\$][^\s]+|-?\d+\'[01xzm-]*|-?\d+|[a-z_]+|[{}\[\]:]')
ESC = {"n": "\n", "t": "\t"}


def unquote(s, line):
    def one(m):
        c = m.group(1)
        return ESC.get(c, c) if not c[0].isdigit() else chr(int(c, 8))
    return re.sub(r"\\([0-7]{3}|.)", one, s[1:-1])


def tokens_of(text, line):
    out, pos = [], 0
    while pos < len(text):
        if text[pos] in " \t":
            pos += 1
            continue
        if text[pos] == "#":
            break
        m = TOKEN.match(text, pos)
        if not m:
            raise Bad(f"line {line}: cannot read `{text[pos:pos + 30]}`")
        out.append(m.group())
        pos = m.end()
    return out


def constant(tok, line):
    """An integer, a bit string (least significant first) or text."""
    if tok[0] == '"':
        return unquote(tok, line)
    if "'" in tok:
        width, bits = tok.split("'")
        if int(width) != len(bits):
            raise Bad(f"line {line}: `{tok[:40]}` does not have {width} bits")
        if set(bits) - set("01xz"):
            raise Bad(f"line {line}: unexpected bit in `{tok[:40]}`")
        return bits[::-1]
    return int(tok)


def is_id(tok):
    return tok[0] in "\\$" and len(tok) > 1


class Reader:
    def __init__(self, text):
        self.design = Design()
        self.module = self.cell = None
        self.attrs = {}
        for n, raw in enumerate(text.split("\n"), 1):
            toks = tokens_of(raw, n)
            if toks:
                self.line(toks, n)
        if self.module or self.attrs:
            raise Bad("the file ends inside a module or after an attribute")

    def take_attrs(self):
        a, self.attrs = self.attrs, {}
        return a

    def sig(self, toks, i, n):
        """The signal at toks[i]: (chunks, next index)."""
        t = toks[i]
        if t == "{":
            parts, i = [], i + 1
            while toks[i] != "}":
                s, i = self.sig(toks, i, n)
                parts.append(s)
            return [c for s in reversed(parts) for c in s], i + 1
        if not is_id(t):
            v = constant(t, n)
            if isinstance(v, str) and t[0] == '"':
                raise Bad(f"line {n}: a string is no signal")
            bits = v if isinstance(v, str) else format(v & 0xFFFFFFFF, "032b")[::-1]
            chunks, i = ([(None, bits)] if bits else []), i + 1
        else:
            w = self.module.wires.get(t)
            if w is None:
                raise Bad(f"line {n}: wire `{t}` is used before it is declared")
            chunks, i = [(t, 0, w.width)], i + 1
        while i < len(toks) and toks[i] == "[":
            hi = lo = int(toks[i + 1])
            i += 2
            if toks[i] == ":":
                lo, i = int(toks[i + 1]), i + 2
            if toks[i] != "]":
                raise Bad(f"line {n}: malformed select")
            i += 1
            if not 0 <= lo <= hi < width(chunks):
                raise Bad(f"line {n}: select [{hi}:{lo}] is outside {width(chunks)} bits")
            chunks = cut(chunks, lo, hi - lo + 1)
        return chunks, i

    def signals(self, toks, i, count, n):
        out = []
        try:
            for _ in range(count):
                s, i = self.sig(toks, i, n)
                out.append(s)
        except IndexError:
            raise Bad(f"line {n}: the line ends inside a signal") from None
        if i != len(toks):
            raise Bad(f"line {n}: unexpected `{toks[i]}`")
        return out

    def line(self, t, n):
        word, d = t[0], self.design
        if word == "autoidx":
            if self.module or d.autoidx is not None:
                raise Bad(f"line {n}: misplaced autoidx")
            d.autoidx = int(t[1])
        elif word == "attribute":
            if self.cell or len(t) != 3 or t[1][0] != "\\":
                raise Bad(f"line {n}: malformed or misplaced attribute")
            if t[1] in self.attrs:
                raise Bad(f"line {n}: attribute `{t[1]}` twice")
            self.attrs[t[1]] = constant(t[2], n)
        elif word == "module":
            if self.module or len(t) != 2 or not is_id(t[1]) or t[1] in d.modules:
                raise Bad(f"line {n}: malformed, nested or repeated module")
            self.module = d.modules[t[1]] = Module(t[1], self.take_attrs(), n)
        elif self.module is None:
            raise Bad(f"line {n}: `{word}` outside a module")
        elif word == "end":
            if self.attrs or len(t) != 1:
                raise Bad(f"line {n}: attributes before `end`, or more on its line")
            if self.cell:
                self.cell = None
            else:
                self.module = None
        elif self.cell:
            c = self.cell
            if word == "parameter":
                i = 2 if t[1] in ("signed", "real") else 1
                if len(t) != i + 2 or not is_id(t[i]) or t[i] in c.params:
                    raise Bad(f"line {n}: malformed or repeated parameter")
                v = constant(t[i + 1], n)
                c.params[t[i]] = int(v) if t[i].endswith(("_POLARITY", "_ENABLE")) and v in ("0", "1") else v
            elif word == "connect":
                if not is_id(t[1]) or t[1] in c.conns:
                    raise Bad(f"line {n}: malformed or repeated connection")
                c.conns[t[1]] = self.signals(t, 2, 1, n)[0]
            else:
                raise Bad(f"line {n}: `{word}` inside a cell")
        elif word == "parameter":
            self.module.params[t[1]] = constant(t[2], n) if len(t) > 2 else None
        elif word == "wire":
            w = Wire()
            w.attrs, w.line = self.take_attrs(), n
            w.width, w.dir, w.port, w.offset, w.upto, w.signed = 1, None, 0, 0, False, False
            i = 1
            while i < len(t) and not is_id(t[i]):
                o = t[i]
                if o in ("upto", "signed"):
                    setattr(w, o, True)
                    i += 1
                elif o in ("width", "offset"):
                    setattr(w, o, int(t[i + 1]))
                    i += 2
                elif o in ("input", "output", "inout"):
                    if w.dir:
                        raise Bad(f"line {n}: a wire with two directions")
                    w.dir, w.port = o, int(t[i + 1])
                    i += 2
                else:
                    raise Bad(f"line {n}: wire option `{o}`")
            if i != len(t) - 1 or w.width < 1:
                raise Bad(f"line {n}: malformed wire")
            w.name = t[i]
            if w.name in self.module.wires or w.name in self.module.memories:
                raise Bad(f"line {n}: `{w.name}` is declared twice")
            self.module.wires[w.name] = w
        elif word == "memory":
            m = {"width": 1, "size": 0, "offset": 0, "attrs": self.take_attrs()}
            i = 1
            while i < len(t) - 1:
                if t[i] not in ("width", "size", "offset"):
                    raise Bad(f"line {n}: memory option `{t[i]}`")
                m[t[i]] = int(t[i + 1])
                i += 2
            if not is_id(t[-1]) or t[-1] in self.module.memories or t[-1] in self.module.wires:
                raise Bad(f"line {n}: malformed or repeated memory")
            self.module.memories[t[-1]] = m
        elif word == "cell":
            if len(t) != 3 or not is_id(t[1]) or not is_id(t[2]) or t[2] in self.module.cells:
                raise Bad(f"line {n}: malformed or repeated cell")
            c = Cell()
            c.type, c.name, c.params, c.conns, c.attrs, c.line = t[1], t[2], {}, {}, self.take_attrs(), n
            self.cell = self.module.cells[t[2]] = c
        elif word == "connect":
            if self.attrs:
                raise Bad(f"line {n}: attributes before `connect`")
            self.module.connects.append((*self.signals(t, 1, 2, n), n))
        else:
            raise Bad(f"line {n}: `{word}` is not expected here")


def parse(text):
    return Reader(text).design


def width(sig):
    return sum(len(c[1]) if c[0] is None else c[2] for c in sig)


def cut(sig, lo, w):
    out, pos = [], 0
    for c in sig:
        cw = len(c[1]) if c[0] is None else c[2]
        a, b = max(pos, lo), min(pos + cw, lo + w)
        if a < b:
            out.append((None, c[1][a - pos:b - pos]) if c[0] is None else (c[0], c[1] + a - pos, b - a))
        pos += cw
    return out


# ---- the rules of the cells ------------------------------------------------------------------
UNARY = {"$not", "$pos", "$neg", "$reduce_and", "$reduce_or", "$reduce_xor", "$reduce_xnor", "$reduce_bool", "$logic_not"}
BINARY = {"$and", "$or", "$xor", "$xnor", "$shl", "$shr", "$sshl", "$sshr", "$shift", "$shiftx", "$lt", "$le", "$eq", "$ne", "$eqx",
          "$nex", "$ge", "$gt", "$add", "$sub", "$mul", "$div", "$mod", "$divfloor", "$modfloor", "$pow", "$logic_and", "$logic_or"}
# type: (parameters, inputs {port: width}, outputs {port: width}); a width is a number, a parameter, or a product
FIXED = {
    "$mux": ("WIDTH", {"A": "WIDTH", "B": "WIDTH", "S": 1}, {"Y": "WIDTH"}),
    "$pmux": ("WIDTH S_WIDTH", {"A": "WIDTH", "B": "WIDTH*S_WIDTH", "S": "S_WIDTH"}, {"Y": "WIDTH"}),
    "$tribuf": ("WIDTH", {"A": "WIDTH", "EN": 1}, {"Y": "WIDTH"}),
    "$lut": ("WIDTH LUT", {"A": "WIDTH"}, {"Y": 1}),
    "$dff": ("WIDTH CLK_POLARITY", {"CLK": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$dffe": ("WIDTH CLK_POLARITY EN_POLARITY", {"CLK": 1, "EN": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$sdff": ("WIDTH CLK_POLARITY SRST_POLARITY SRST_VALUE", {"CLK": 1, "SRST": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$sdffe": ("WIDTH CLK_POLARITY EN_POLARITY SRST_POLARITY SRST_VALUE", {"CLK": 1, "SRST": 1, "EN": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$adff": ("WIDTH CLK_POLARITY ARST_POLARITY ARST_VALUE", {"CLK": 1, "ARST": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$adffe": ("WIDTH CLK_POLARITY EN_POLARITY ARST_POLARITY ARST_VALUE", {"CLK": 1, "ARST": 1, "EN": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$aldff": ("WIDTH CLK_POLARITY ALOAD_POLARITY", {"CLK": 1, "ALOAD": 1, "AD": "WIDTH", "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$aldffe": ("WIDTH CLK_POLARITY EN_POLARITY ALOAD_POLARITY", {"CLK": 1, "EN": 1, "ALOAD": 1, "AD": "WIDTH", "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$dffsr": ("WIDTH CLK_POLARITY SET_POLARITY CLR_POLARITY", {"CLK": 1, "SET": "WIDTH", "CLR": "WIDTH", "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$dffsre": ("WIDTH CLK_POLARITY SET_POLARITY CLR_POLARITY EN_POLARITY", {"CLK": 1, "SET": "WIDTH", "CLR": "WIDTH", "EN": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$dlatch": ("WIDTH EN_POLARITY", {"EN": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$adlatch": ("WIDTH EN_POLARITY ARST_POLARITY ARST_VALUE", {"EN": 1, "ARST": 1, "D": "WIDTH"}, {"Q": "WIDTH"}),
    "$memrd": ("MEMID ABITS WIDTH CLK_ENABLE CLK_POLARITY TRANSPARENT", {"CLK": 1, "EN": 1, "ADDR": "ABITS"}, {"DATA": "WIDTH"}),
    "$memwr": ("MEMID ABITS WIDTH CLK_ENABLE CLK_POLARITY PRIORITY", {"CLK": 1, "EN": "WIDTH", "ADDR": "ABITS", "DATA": "WIDTH"}, {}),
    "$meminit": ("MEMID ABITS WIDTH WORDS PRIORITY", {"ADDR": "ABITS", "DATA": "WIDTH*WORDS"}, {}),
}
SAME_SIGN = {"$and", "$or", "$xor", "$xnor", "$lt", "$le", "$eq", "$ne", "$eqx", "$nex", "$ge", "$gt", "$add", "$sub", "$mul", "$div", "$mod"}
FFS = {"$dff", "$dffe", "$sdff", "$sdffe", "$adff", "$adffe", "$aldff", "$aldffe", "$dffsr", "$dffsre"}
BITWISE = {"$and", "$or", "$xor", "$xnor", "$not", "$mux", "$pmux", "$tribuf", "$dlatch", "$adlatch"}


def shape(cell):
    """(parameters, inputs, outputs) with widths as numbers, or a problem."""
    p = {k[1:]: v for k, v in cell.params.items()}
    if cell.type in UNARY:
        names, ins, outs = "A_SIGNED A_WIDTH Y_WIDTH", {"A": "A_WIDTH"}, {"Y": "Y_WIDTH"}
    elif cell.type in BINARY:
        names, ins, outs = "A_SIGNED A_WIDTH B_SIGNED B_WIDTH Y_WIDTH", {"A": "A_WIDTH", "B": "B_WIDTH"}, {"Y": "Y_WIDTH"}
    else:
        names, ins, outs = FIXED[cell.type]
    if set(names.split()) != set(p):
        return f"parameters {sorted(p)}, expected {sorted(names.split())}"

    def num(w):
        if isinstance(w, int):
            return w
        r = 1
        for f in w.split("*"):
            r *= p[f]
        return r
    for k, v in p.items():
        if k in ("MEMID", "LUT", "ARST_VALUE", "SRST_VALUE"):
            continue
        if not isinstance(v, int) or v < 0 or (k.endswith(("POLARITY", "SIGNED", "ENABLE")) and v > 1) or (k.endswith("WIDTH") and v < 1):
            return f"parameter {k} = {v!r}"
    return p, {k: num(w) for k, w in ins.items()}, {k: num(w) for k, w in outs.items()}


def check(design, unknown_ok=False):
    """Everything that is wrong, as text."""
    bad = []
    for m in design.modules.values():
        def say(line, what, m=m):
            bad.append(f"{m.name}: line {line}: {what}")
        blackbox = bool(m.attrs.get("\\blackbox"))
        ids = sorted(w.port for w in m.wires.values() if w.dir)
        if ids != list(range(1, len(ids) + 1)):
            say(m.line, f"port numbers {ids}")
        if blackbox and (m.cells or m.connects):
            say(m.line, "a black box with contents")
        for w in m.wires.values():
            if "\\init" in w.attrs:
                v = w.attrs["\\init"]
                if (len(v) if isinstance(v, str) else 32) != w.width:
                    say(w.line, f"init of `{w.name}` has another width")
        drivers = {}   # (wire, bit) -> [(what, tristate)]
        used = set()

        def drive(sig, what, line, tri=False):
            for c in sig:
                if c[0] is None:
                    say(line, f"{what} drives a constant")
                    continue
                if m.wires[c[0]].dir == "input":
                    say(line, f"{what} drives the input `{c[0]}`")
                for b in range(c[1], c[1] + c[2]):
                    drivers.setdefault((c[0], b), []).append((what, tri))

        def use(sig):
            for c in sig:
                if c[0] is not None:
                    used.update((c[0], b) for b in range(c[1], c[1] + c[2]))
        for lhs, rhs, line in m.connects:
            if width(lhs) != width(rhs):
                say(line, f"connect of {width(rhs)} bits to {width(lhs)}")
            drive(lhs, "connect", line)
            use(rhs)
        priorities = {}
        for c in m.cells.values():
            if c.type[0] == "$" and c.type in UNARY | BINARY | set(FIXED):
                s = shape(c)
                if isinstance(s, str):
                    say(c.line, f"{c.type}: {s}")
                    continue
                p, ins, outs = s
                if set(k[1:] for k in c.conns) != set(ins) | set(outs):
                    say(c.line, f"{c.type}: ports {sorted(c.conns)}")
                    continue
                for port, w in {**ins, **outs}.items():
                    if width(c.conns["\\" + port]) != w:
                        say(c.line, f"{c.type}: \\{port} has {width(c.conns[chr(92) + port])} bits, expected {w}")
                if c.type in SAME_SIGN and p["A_SIGNED"] != p["B_SIGNED"]:
                    say(c.line, f"{c.type}: operands of different signs")
                if c.type == "$lut" and len(p["LUT"] if isinstance(p["LUT"], str) else format(p["LUT"], "032b")) != 1 << p["WIDTH"]:
                    say(c.line, "$lut: the table has another size")
                if "ARST_VALUE" in p and (len(p["ARST_VALUE"]) if isinstance(p["ARST_VALUE"], str) else 32) != p["WIDTH"]:
                    say(c.line, f"{c.type}: ARST_VALUE has another width")
                if "MEMID" in p:
                    mem = m.memories.get(p["MEMID"])
                    if mem is None:
                        say(c.line, f"{c.type}: no memory `{p['MEMID']}`")
                    elif mem["width"] != p["WIDTH"]:
                        say(c.line, f"{c.type}: words of another width")
                    if "PRIORITY" in p and (c.type, p["MEMID"], p["PRIORITY"]) in priorities:
                        say(c.line, f"{c.type}: a priority used twice")
                    if "PRIORITY" in p:
                        priorities[(c.type, p["MEMID"], p["PRIORITY"])] = 1
                if c.type == "$meminit" and any(x[0] is not None for x in c.conns["\\ADDR"] + c.conns["\\DATA"]):
                    say(c.line, "$meminit: not constant")
                for port in ins:
                    use(c.conns["\\" + port])
                for port in outs:
                    drive(c.conns["\\" + port], c.name, c.line, c.type == "$tribuf")
                continue
            child = design.modules.get(c.type)
            if child is None:
                if not unknown_ok:
                    say(c.line, f"no module or cell type `{c.type}`")
                for s in c.conns.values():
                    use(s)
                continue
            if c.params and not child.attrs.get("\\blackbox"):
                say(c.line, "parameters on an instance of a finished module")
            for port, s in c.conns.items():
                w = child.wires.get(port)
                if w is None or not w.dir:
                    say(c.line, f"`{c.type}` has no port `{port}`")
                    continue
                if w.width != width(s):
                    say(c.line, f"port `{port}` has {w.width} bits, {width(s)} are connected")
                if w.dir != "output":
                    use(s)
                if w.dir != "input":
                    drive(s, c.name, c.line, w.dir == "inout" or driven_by_tristate(design, child, port))
        for (wire, bit), ds in drivers.items():
            if len(ds) > 1 and not all(t for _, t in ds):
                say(m.wires[wire].line, f"`{wire}` [{bit}] has {len(ds)} drivers: {', '.join(d for d, _ in ds[:3])}")
        if not blackbox:
            for w in m.wires.values():
                if w.dir == "output":
                    used.update((w.name, b) for b in range(w.width))
    return bad


def driven_by_tristate(design, module, port, seen=()):
    for c in module.cells.values():
        if c.type == "$tribuf" and any(x[0] == port for x in c.conns["\\Y"]):
            return True
        child = design.modules.get(c.type)
        if child and (module.name, port) not in seen:
            for p, s in c.conns.items():
                w = child.wires.get(p)
                if w and w.dir != "input" and any(x[0] == port for x in s):
                    if w.dir == "inout" or driven_by_tristate(design, child, p, seen + ((module.name, port),)):
                        return True
    return False


# ---- flattened netlist -------------------------------------------------------------------------
class Flat:
    """All instances of a design as one list of cells over numbered wires."""

    def __init__(self, design, top):
        self.width, self.names, self.init = [], {}, {}
        self.cells, self.connects, self.memories, self.ports = [], [], [], {}
        self.build(design, design.modules[top], "", {})
        for w in design.modules[top].ports():
            self.ports[w.name] = (self.names[w.name][0][0], w.dir, w.width)
            if w.dir == "inout":   # what is outside drives it, too: two more inputs, `p` and `p$on`
                value, on = self.new(w.width), self.new(1)
                self.ports[w.name] = (value, "inout", w.width)
                self.ports[w.name + "$on"] = (on, "input", 1)
                self.cells.append(("$tribuf", "outside", {"WIDTH": w.width}, {"A": [(value, 0, w.width)], "EN": [(on, 0, 1)], "Y": self.names[w.name]}))

    def new(self, w):
        self.width.append(w)
        return len(self.width) - 1

    def build(self, design, m, path, bound):
        where = {}
        for w in m.wires.values():
            sig = bound.get(w.name)
            if sig is None:
                sig = [(self.new(w.width), 0, w.width)]
            where[w.name] = sig
            self.names["\\" + path + w.name[1:] if w.name[0] == "\\" else path + w.name] = sig
            if "\\init" in w.attrs:
                v = w.attrs["\\init"]
                self.init_bits(sig, v if isinstance(v, str) else format(v, "032b")[::-1])

        def get(sig):
            out = []
            for c in sig:
                if c[0] is None:
                    out.append(c)
                else:
                    out += cut(where[c[0]], c[1], c[2])
            return out
        mems = {}
        for name, mem in m.memories.items():
            mems[name] = len(self.memories)
            self.memories.append(dict(mem, name=path + name, init=[]))
        for lhs, rhs, _ in m.connects:
            self.connects.append((get(lhs), get(rhs)))
        for c in m.cells.values():
            child = design.modules.get(c.type)
            if child is None:
                p = {k[1:]: v for k, v in c.params.items()}
                conns = {k[1:]: get(s) for k, s in c.conns.items()}
                if "MEMID" in p:
                    p["MEMID"] = mems[p["MEMID"]]
                if c.type == "$meminit":
                    self.memories[p["MEMID"]]["init"].append((p["PRIORITY"], conns["ADDR"], conns["DATA"]))
                else:
                    self.cells.append((c.type, path + c.name, p, conns))
                continue
            self.build(design, child, path + c.name.lstrip("\\") + ".", {k: get(s) for k, s in c.conns.items()})

    def init_bits(self, sig, bits):
        pos = 0
        for c in sig:
            if c[0] is not None:
                for i in range(c[2]):
                    if bits[pos + i] in "01":
                        self.init[(c[0], c[1] + i)] = bits[pos + i]
            pos += len(c[1]) if c[0] is None else c[2]


OUT = {"$memrd": "DATA", "$tribuf": "Y", "$dlatch": "Q", "$adlatch": "Q", **{t: "Q" for t in FFS}}


def output_of(kind):
    return OUT.get(kind, "Y")


def order(flat):
    """Cells and connects so that, but for loops, everything is computed before it is used.
    Also the loops, bit by bit: names of cells on a cycle."""
    nodes = [("connect", "connect", {}, {"A": r, "Y": l}) for l, r in flat.connects] + flat.cells
    comb = [n for n in nodes if n[0] not in ("$memwr",)]
    driver = {}
    for i, n in enumerate(comb):
        for c in n[3].get(output_of(n[0]), []):
            if c[0] is not None:
                driver.setdefault(c[0], []).append((c[1], c[1] + c[2], i))
    succ = []
    for kind, _, _, conns in comb:
        deps = set()
        for port, sig in conns.items():
            if port == output_of(kind) or (kind in FFS and port in ("CLK", "D", "EN", "SRST")):
                continue
            for c in sig:
                if c[0] is not None:
                    for lo, hi, i in driver.get(c[0], ()):
                        if lo < c[1] + c[2] and c[1] < hi:
                            deps.add(i)
        succ.append(sorted(deps))
    # Tarjan, iteratively: components come out in dependency order.
    index, low, on, stack, out, loops, count = {}, {}, set(), [], [], [], 0
    for root in range(len(comb)):
        if root in index:
            continue
        work = [(root, 0)]
        while work:
            v, k = work.pop()
            if k == 0:
                index[v] = low[v] = count
                count += 1
                stack.append(v)
                on.add(v)
            for j in range(k, len(succ[v])):
                w = succ[v][j]
                if w not in index:
                    work.append((v, j + 1))
                    work.append((w, 0))
                    break
                if w in on:
                    low[v] = min(low[v], index[w])
            else:
                if low[v] == index[v]:
                    comp = []
                    while True:
                        w = stack.pop()
                        on.discard(w)
                        comp.append(w)
                        if w == v:
                            break
                    out += sorted(comp)
                    if len(comp) > 1 or v in succ[v]:
                        loops.append(comp)
                if work:
                    u = work[-1][0]
                    low[u] = min(low[u], low[v])
    return [comb[i] for i in out], [[comb[i] for i in comp] for comp in loops]


def bit_loops(loops):
    """Of the components that are cycles of words, those that are cycles of bits."""
    real = []
    for comp in loops:
        edges, seen_out = {}, set()
        for kind, name, p, conns in comp:
            y = [(c[0], b) for c in conns[output_of(kind)] for b in (range(c[1], c[1] + c[2]) if c[0] is not None else ())]
            seen_out.update(y)
            w = len(y)
            for port, sig in conns.items():
                if port == output_of(kind):
                    continue
                bits = [((c[0], c[1] + i) if c[0] is not None else None) for c in sig for i in range(len(c[1]) if c[0] is None else c[2])]
                by_bit = kind == "connect" or (kind in BITWISE and port not in ("S", "EN"))
                for i, b in enumerate(bits):
                    if b is None:
                        continue
                    if by_bit:
                        edges.setdefault(b, set()).update([y[i % w]])
                    elif kind in ("$add", "$sub", "$mul", "$neg"):   # carries go up
                        edges.setdefault(b, set()).update(y[i:] if i < len(bits) - 1 else y[min(i, w - 1):])
                    else:
                        edges.setdefault(b, set()).update(y)
        state = {}
        for root in list(edges):
            if root in state:
                continue
            path = [(root, iter(edges.get(root, ())))]
            state[root] = 1
            while path:
                v, it = path[-1]
                for w in it:
                    if state.get(w) == 1:
                        real.append([c[1] for c in comp])
                        path = []
                        break
                    if w not in state:
                        state[w] = 1
                        path.append((w, iter(edges.get(w, ()))))
                        break
                else:
                    state[v] = 2
                    path.pop()
            else:
                continue
            break
    return real


# ---- values ------------------------------------------------------------------------------------
def signed(v, w):
    return v - (1 << w) if w and v >> (w - 1) & 1 else v


def shift2(a, b, w, fill):
    """`$shiftx`: (a >> b), bits from outside a are fill's."""
    aw = a[1]
    full = (1 << w) - 1
    a = a[0]
    if b >= aw or b <= -w:
        return fill & full
    if b >= 0:
        r = a >> b
        inside = aw - b
        return (r | (fill >> 0 << inside)) & full if inside < w else r & full
    return ((a << -b) | (fill & ((1 << -b) - 1)) | (fill << (aw - b))) & full


def cell2(kind, p, a, b, s, fill):
    """The two-state result of a combinational cell on integers."""
    if kind in UNARY or kind in BINARY:
        y = (1 << p["Y_WIDTH"]) - 1
        aw = p["A_WIDTH"]
        sa = signed(a, aw) if p["A_SIGNED"] else a
        if kind in UNARY:
            if kind == "$not":
                return ~sa & y
            if kind == "$pos":
                return sa & y
            if kind == "$neg":
                return -sa & y
            if kind == "$reduce_and":
                return int(a == (1 << aw) - 1)
            if kind in ("$reduce_or", "$reduce_bool"):
                return int(a != 0)
            if kind == "$logic_not":
                return int(a == 0)
            return (bin(a).count("1") & 1) ^ (kind == "$reduce_xnor")
        bw = p["B_WIDTH"]
        sb = signed(b, bw) if p["B_SIGNED"] else b
        if kind == "$and":
            return sa & sb & y
        if kind == "$or":
            return (sa | sb) & y
        if kind == "$xor":
            return (sa ^ sb) & y
        if kind == "$xnor":
            return ~(sa ^ sb) & y
        if kind == "$add":
            return (sa + sb) & y
        if kind == "$sub":
            return (sa - sb) & y
        if kind == "$mul":
            return (sa * sb) & y
        if kind in ("$div", "$mod"):
            if sb == 0:
                return fill & y
            q = abs(sa) // abs(sb) * (1 if (sa < 0) == (sb < 0) else -1)
            return (q if kind == "$div" else sa - q * sb) & y
        if kind == "$pow":
            if sb < 0:
                if sa == 0:
                    return fill & y
                return (1 if sa == 1 or (sa == -1 and sb % 2 == 0) else -1 if sa == -1 else 0) & y
            return pow(sa, sb, y + 1) & y
        if kind in ("$shl", "$sshl"):
            return sa << b & y if b <= p["Y_WIDTH"] else 0
        if kind == "$shr":
            return (sa & ((1 << max(aw, p["Y_WIDTH"])) - 1)) >> b & y
        if kind == "$sshr":
            return sa >> b & y
        if kind == "$shiftx":
            return shift2((a, aw), sb, p["Y_WIDTH"], fill)
        if kind == "$shift":
            ext = sa & ((1 << max(aw, p["Y_WIDTH"])) - 1)
            return (ext >> sb if sb >= 0 else ext << min(-sb, p["Y_WIDTH"])) & y
        if kind == "$logic_and":
            return int(a != 0 and b != 0)
        if kind == "$logic_or":
            return int(a != 0 or b != 0)
        return int({"$lt": sa < sb, "$le": sa <= sb, "$gt": sa > sb, "$ge": sa >= sb, "$eq": sa == sb, "$ne": sa != sb, "$eqx": sa == sb, "$nex": sa != sb}[kind])
    if kind == "$mux":
        return b if s else a
    if kind == "$pmux":
        w, hit = p["WIDTH"], None
        for i in range(p["S_WIDTH"]):
            if s >> i & 1:
                if hit is not None:
                    return fill & ((1 << w) - 1)
                hit = b >> (i * w) & ((1 << w) - 1)
        return a if hit is None else hit
    if kind == "$lut":
        return lut_table(p) >> a & 1
    raise Bad(f"no evaluation of {kind}")


def lut_table(p):
    t = p["LUT"]
    return t if isinstance(t, int) else int(t[::-1].replace("x", "0"), 2)


def spread(x, w):
    """A signed operand's sign bit, known or not, over w bits."""
    return x


def cell4(kind, p, a, b, s):
    """Four-state: operands and result are (value, unknown); z counts as unknown."""
    (av, ax), (bv, bx), (sv, sx) = a, b, s
    if kind in UNARY or kind in BINARY:
        yw = p["Y_WIDTH"]
        y = (1 << yw) - 1
        aw, bw = p["A_WIDTH"], p.get("B_WIDTH", 0)

        def ext(v, x, w, sgn):
            if sgn and w < yw:
                hi = y & ~((1 << w) - 1)
                v |= hi if v >> (w - 1) & 1 else 0
                x |= hi if x >> (w - 1) & 1 else 0
            return v & y, x & y
        if kind in ("$and", "$or", "$xor", "$xnor", "$not"):
            av, ax = ext(av, ax, aw, p["A_SIGNED"])
            if kind == "$not":
                return ~av & y & ~ax, ax
            bv, bx = ext(bv, bx, bw, p["B_SIGNED"])
            if kind == "$and":
                zero = (~av & ~ax) | (~bv & ~bx)
                x = (ax | bx) & ~zero
                return av & bv & ~x & y, x & y
            if kind == "$or":
                one = (av & ~ax) | (bv & ~bx)
                x = (ax | bx) & ~one
                return (one & y), x & y
            x = ax | bx
            return ((av ^ bv) if kind == "$xor" else ~(av ^ bv)) & ~x & y, x
        if kind in ("$reduce_and", "$reduce_or", "$reduce_bool", "$logic_not"):
            full = (1 << aw) - 1
            if kind == "$reduce_and":
                r = (0, 0) if ~av & ~ax & full else (0, 1) if ax else (1, 0)
            else:
                r = (1, 0) if av & ~ax else (0, 1) if ax else (0, 0)
                if kind == "$logic_not" and not r[1]:
                    r = (1 - r[0], 0)
            return r
        if kind in ("$logic_and", "$logic_or"):
            ta = (1, 0) if av & ~ax else (0, 1) if ax else (0, 0)
            tb = (1, 0) if bv & ~bx else (0, 1) if bx else (0, 0)
            key = (0, 0) if kind == "$logic_and" else (1, 0)
            return key if key in (ta, tb) else (0, 1) if ta[1] or tb[1] else ta
        if kind in ("$eq", "$ne", "$eqx", "$nex"):
            n = max(aw, bw)
            full = (1 << n) - 1
            if p["A_SIGNED"]:
                av, bv = signed(av, aw) & full, signed(bv, bw) & full
                ax, bx = signed(ax, aw) & full, signed(bx, bw) & full
            if kind in ("$eqx", "$nex"):
                return int(((av & ~ax, ax) == (bv & ~bx, bx)) == (kind == "$eqx")), 0
            if (av ^ bv) & ~(ax | bx):
                return int(kind == "$ne"), 0
            return (0, 1) if ax | bx else (int(kind == "$eq"), 0)
        if kind == "$shiftx" and not bx:
            sb = signed(bv, bw) if p["B_SIGNED"] else bv
            x = shift2((ax, aw), sb, yw, -1)
            return shift2((av, aw), sb, yw, 0) & ~x, x
        if kind in ("$shl", "$sshl", "$shr", "$sshr", "$shift") and not bx:
            q = dict(p, B_WIDTH=bw)
            x = cell2(kind, q, ax, bv, 0, 0)
            return cell2(kind, q, av, bv, 0, 0) & ~x, x
        if ax or bx:
            return 0, y
        lo, hi = cell2(kind, p, av, bv, 0, 0), cell2(kind, p, av, bv, 0, -1)
        return lo & hi, lo ^ hi
    if kind == "$mux":
        if sx:
            x = ax | bx | (av ^ bv)
            return av & ~x, x
        return b if sv else a
    if kind == "$pmux":
        w = p["WIDTH"]
        full = (1 << w) - 1
        if sx or bin(sv).count("1") > 1:
            return 0, full
        for i in range(p["S_WIDTH"]):
            if sv >> i & 1:
                return bv >> (i * w) & full, bx >> (i * w) & full
        return a
    if kind == "$lut":
        t = lut_table(p)
        if not ax:
            return t >> av & 1, 0
        seen = set()
        bits = [i for i in range(p["WIDTH"]) if ax >> i & 1]
        for k in range(1 << len(bits)):
            seen.add(t >> (av & ~ax | sum((k >> j & 1) << i for j, i in enumerate(bits))) & 1)
        return (seen.pop(), 0) if len(seen) == 1 else (0, 1)
    raise Bad(f"no evaluation of {kind}")


# ---- simulation ----------------------------------------------------------------------------------
class Sim:
    """Zero-delay simulation: combinational cells to a fixed point, then every register whose
    clock had its edge, together; again until nothing moves. `four`: values have unknown bits;
    else what is unknown (x, an undriven wire, a register without a start value) is `fill`
    (0 or 1) everywhere."""

    def __init__(self, design, top=None, four=False, fill=0):
        self.flat = f = design if isinstance(design, Flat) else Flat(design, top or design.top())
        self.four, self.fill = four, -1 if fill else 0
        n = len(f.width)
        full = [(1 << w) - 1 for w in f.width]
        self.v = [self.fill & m for m in full] if not four else [0] * n
        self.x = list(full) if four else [0] * n
        for (w, b), c in f.init.items():
            self.v[w] = self.v[w] & ~(1 << b) | (int(c) << b)
            self.x[w] &= ~(1 << b)
        self.mem = []
        for m in f.memories:
            full_word = (1 << m["width"]) - 1
            words = {}
            for _, addr, data in sorted(m["init"], key=lambda i: i[0]):
                at, xa = self.get(addr)
                dv, dx = self.get(data)
                for k in range(width(data) // m["width"]):
                    words[at + k] = (dv >> k * m["width"] & full_word, dx >> k * m["width"] & full_word)
            self.mem.append(words)
        nodes, self.loops = order(f)
        self.ffs = [c for c in nodes if c[0] in FFS]
        self.writes = sorted((c for c in f.cells if c[0] == "$memwr"), key=lambda c: c[2]["PRIORITY"])
        self.code = self.compile(nodes)
        self.clocks = None   # until the first inputs are there

    # -- signals
    def get(self, sig):
        v = x = pos = 0
        for c in sig:
            if c[0] is None:
                for i, b in enumerate(c[1]):
                    if b == "1":
                        v |= 1 << (pos + i)
                    elif b in "xz":
                        if self.four:
                            x |= 1 << (pos + i)
                        elif self.fill:
                            v |= 1 << (pos + i)
                pos += len(c[1])
            else:
                m = (1 << c[2]) - 1
                v |= (self.v[c[0]] >> c[1] & m) << pos
                x |= (self.x[c[0]] >> c[1] & m) << pos
                pos += c[2]
        return v, x

    def put(self, sig, v, x):
        for c in sig:
            if c[0] is not None:
                m = (1 << c[2]) - 1
                self.v[c[0]] = self.v[c[0]] & ~(m << c[1]) | (v & m) << c[1]
                self.x[c[0]] = self.x[c[0]] & ~(m << c[1]) | (x & m) << c[1]
            w = len(c[1]) if c[0] is None else c[2]
            v >>= w
            x >>= w

    # -- the combinational part as Python source: one line or two per cell
    def text(self, sig, plane):
        parts, pos, const = [], 0, 0
        for c in sig:
            if c[0] is None:
                for i, b in enumerate(c[1]):
                    one = b == "1" if plane == "V" and self.four else b in "xz" if plane == "X" else b == "1" or (b in "xz" and self.fill)
                    const |= int(bool(one)) << (pos + i)
                pos += len(c[1])
                continue
            e = f"{plane}[{c[0]}]"
            if c[1]:
                e = f"({e} >> {c[1]})"
            if c[1] + c[2] < self.flat.width[c[0]]:
                e = f"({e} & {(1 << c[2]) - 1})"
            parts.append(f"{e} << {pos}" if pos else e)
            pos += c[2]
        if const or not parts:
            parts.append(str(const))
        return parts[0] if len(parts) == 1 and "<<" not in parts[0] else "(" + " | ".join(f"({p})" for p in parts) + ")"

    def store(self, sig, names, ind=" "):
        out, pos = [], 0
        for c in sig:
            if c[0] is None:
                pos += len(c[1])
                continue
            m = (1 << c[2]) - 1
            for plane, name in names:
                e = f"{name} >> {pos}" if pos else name
                if pos + c[2] < width(sig) or pos:
                    e = f"({e}) & {m}"
                if c[1] == 0 and c[2] == self.flat.width[c[0]]:
                    out.append(f"{ind}{plane}[{c[0]}] = {e}")
                else:
                    out.append(f"{ind}{plane}[{c[0]}] = {plane}[{c[0]}] & {~(m << c[1])} | ({e}) << {c[1]}")
            pos += c[2]
        return out

    def compile(self, nodes):
        four, lines, env = self.four, ["def run(V, X, M, F):"], {"cell2": cell2, "cell4": cell4}
        names = [("V", "r"), ("X", "u")] if four else [("V", "r")]
        tri = {}
        for i, (kind, name, p, conns) in enumerate(nodes):
            def g(port, conns=conns):
                return f"({self.text(conns[port], 'V')}, {self.text(conns[port], 'X')})" if four else self.text(conns[port], "V")

            def raw(port, plane="V", conns=conns):
                return self.text(conns[port], plane)
            y = conns[output_of(kind)]
            if kind == "connect":
                lines.append(f" r = {raw('A')}")
                if four:
                    lines.append(f" u = {raw('A', 'X')}")
                lines += self.store(y, names)
            elif kind == "$tribuf":
                for c in y:
                    tri.setdefault(c[0], []).append((conns, c))
                lines.append(("tri", i, conns))
            elif kind == "$memrd":
                m = p["MEMID"]
                w = (1 << p["WIDTH"]) - 1
                mem = self.flat.memories[m]
                lines.append(f" a = {raw('ADDR')}")
                miss = "(0, " + str(w) + ")" if four else f"(F & {w}, 0)"
                lines.append(f" r, u = M[{m}].get(a, {miss}) if {mem['offset']} <= a < {mem['offset'] + mem['size']}" + (f" and not {raw('ADDR', 'X')}" if four else "") + f" else {miss}")
                if not four:
                    lines.append(" r = r & ~u | F & u")
                lines += self.store(y, names)
            elif kind == "$adlatch":   # two latches in a row of priority: the asynchronous value wins
                lines += self.latch(p["EN_POLARITY"], raw("EN"), raw("EN", "X"), raw("D"), raw("D", "X"), y, names, raw("Q"), raw("Q", "X"))
                bits = p["ARST_VALUE"] if isinstance(p["ARST_VALUE"], str) else format(p["ARST_VALUE"], "032b")[::-1]
                lines += self.latch(p["ARST_POLARITY"], raw("ARST"), raw("ARST", "X"), self.text([(None, bits)], "V"), self.text([(None, bits)], "X"), y, names, raw("Q"), raw("Q", "X"))
            elif kind == "$dlatch" or kind in FFS:
                if kind == "$dlatch":
                    en, pol, data = "EN", p["EN_POLARITY"], "D"
                elif kind in ("$aldff", "$aldffe"):
                    en, pol, data = "ALOAD", p["ALOAD_POLARITY"], "AD"
                elif kind in ("$adff", "$adffe"):
                    en, pol, data = "ARST", p["ARST_POLARITY"], None
                elif kind in ("$dffsr", "$dffsre"):
                    lines.append(f" s, c = {raw('SET')}, {raw('CLR')}")
                    if not p["SET_POLARITY"]:
                        lines.append(f" s ^= {(1 << p['WIDTH']) - 1}")
                    if not p["CLR_POLARITY"]:
                        lines.append(f" c ^= {(1 << p['WIDTH']) - 1}")
                    lines.append(" if s | c:")
                    lines.append(f"  r = ({raw('Q')} | s) & ~c")
                    if four:
                        lines.append(f"  u = {raw('Q', 'X')} & ~s & ~c")
                    lines += self.store(y, names, "  ")
                    continue
                else:
                    continue
                if data:
                    v, x = raw(data), raw(data, "X")
                else:
                    bits = p["ARST_VALUE"]
                    bits = bits if isinstance(bits, str) else format(bits, "032b")[::-1]
                    v, x = self.text([(None, bits)], "V"), self.text([(None, bits)], "X")
                lines += self.latch(pol, raw(en), raw(en, "X"), v, x, y, names, raw("Q"), raw("Q", "X"))
            else:
                env[f"P{i}"] = p
                zero = "(0, 0)" if four else "0"
                a, b, s = g("A"), g("B") if "B" in conns else zero, g("S") if "S" in conns else zero
                if four:
                    lines.append(f" r, u = cell4({kind!r}, P{i}, {a}, {b}, {s})")
                else:
                    lines.append(f" r = {self.quick(kind, p, a, b, s) or f'cell2({kind!r}, P{i}, {a}, {b}, {s}, F)'}")
                lines += self.store(y, names)
        # Tristate buffers of one wire together: what is on, else unknown.
        out, done = [], set()
        for l in lines:
            if isinstance(l, str):
                out.append(l)
                continue
            for c in l[2]["Y"]:
                if c[0] in done:
                    continue
                done.add(c[0])
                full = (1 << self.flat.width[c[0]]) - 1
                out.append(" r = u = o = 0")
                for conns, part in tri[c[0]]:
                    pos = 0
                    for q in conns["Y"]:
                        if q == part:
                            break
                        pos += q[2]
                    m = (1 << part[2]) - 1
                    if four:
                        out.append(f" if {self.text(conns['EN'], 'X')}: u |= {m << part[1]}")
                    out.append(f" if {self.text(conns['EN'], 'V')}:")
                    out.append(f"  t = ({self.text(conns['A'], 'V')} >> {pos} & {m}) << {part[1]}; u |= (r ^ t) & o & {m << part[1]}; r |= t; o |= {m << part[1]}")
                    if four:
                        out.append(f"  u |= ({self.text(conns['A'], 'X')} >> {pos} & {m}) << {part[1]}")
                covered = 0
                for _, part in tri[c[0]]:
                    covered |= ((1 << part[2]) - 1) << part[1]
                out.append(f" u |= {covered} & ~o & {full}")
                if four:
                    out.append(f" V[{c[0]}] = V[{c[0]}] & {~covered} | r & ~u; X[{c[0]}] = X[{c[0]}] & {~covered} | u")
                else:
                    out.append(f" V[{c[0]}] = V[{c[0]}] & {~covered} | r & ~u | F & u")
        out.append(" return")
        exec("\n".join(out), env)   # noqa: S102 -- source made above from numbers only
        return env["run"]

    def latch(self, polarity, en, enx, v, x, y, names, q, qx):
        if not self.four:
            return [f" if {en} == {polarity}:", f"  r = {v}"] + self.store(y, names, "  ")
        return [f" e = {enx}", f" if e or {en} == {polarity}:", f"  r, u = {v}, {x}", f"  if e: u = u | {qx} | (r ^ {q}); r &= ~u"] + self.store(y, names, "  ")

    @staticmethod
    def quick(kind, p, a, b, s):
        """The common cells written out: a call per cell is most of the time."""
        if kind == "$mux":
            return f"{b} if {s} else {a}"
        if kind in ("$reduce_or", "$reduce_bool"):
            return f"1 if {a} else 0"
        if kind == "$logic_not":
            return f"0 if {a} else 1"
        if kind in BINARY and not p["A_SIGNED"] and not p["B_SIGNED"]:
            y = (1 << p["Y_WIDTH"]) - 1
            op = {"$and": "&", "$or": "|", "$xor": "^", "$add": "+", "$sub": "-", "$mul": "*"}.get(kind)
            if op:
                return f"({a} {op} {b}) & {y}"
            op = {"$eq": "==", "$ne": "!=", "$lt": "<", "$le": "<=", "$gt": ">", "$ge": ">="}.get(kind)
            if op:
                return f"1 if {a} {op} {b} else 0"
        if kind == "$not" and not p["A_SIGNED"]:
            return f"{a} ^ {(1 << p['Y_WIDTH']) - 1}"
        return None

    def settle(self):
        for _ in range(1000):
            v, x = list(self.v), list(self.x)
            self.code(self.v, self.x, self.mem, self.fill)
            if v == self.v and x == self.x:
                return
        raise Bad("the combinational logic does not settle")

    def step(self, inputs):
        """New values for inputs ({name: value or (value, unknown)}), then everything that follows."""
        for name, val in inputs.items():
            w, _, bits = self.flat.ports["\\" + name]
            v, x = val if isinstance(val, tuple) else (val, 0)
            self.v[w], self.x[w] = v & ((1 << bits) - 1), x
        for _ in range(1000):
            self.settle()
            now = [self.get(c[3]["CLK"]) for c in self.ffs + self.writes]
            if self.clocks is None:   # the state at the start: no edge has happened
                self.clocks = now
                return
            todo = []
            for i, (kind, _, p, conns) in enumerate(self.ffs + self.writes):
                was, new = self.clocks[i], now[i]
                if was == new or new[1] or new[0] != p["CLK_POLARITY"]:
                    continue   # an edge from or to x is no edge here: compared only where both are known
                if was[1]:
                    todo.append((kind, p, conns, None, None))
                    continue
                if kind == "$memwr":
                    todo.append((kind, p, conns, self.get(conns["EN"]), (self.get(conns["ADDR"]), self.get(conns["DATA"]))))
                elif "SRST" in conns and self.get(conns["SRST"])[1]:
                    todo.append((kind, p, conns, None, None))
                elif "SRST" in conns and self.get(conns["SRST"])[0] == p["SRST_POLARITY"]:   # whatever EN is
                    bits = p["SRST_VALUE"]
                    bits = bits if isinstance(bits, str) else format(bits, "032b")[::-1]
                    todo.append((kind, p, conns, 1, (sum(1 << i for i, b in enumerate(bits) if b == "1"), sum(1 << i for i, b in enumerate(bits) if b not in "01"))))
                elif "EN" not in conns or self.get(conns["EN"]) == (p["EN_POLARITY"], 0):
                    todo.append((kind, p, conns, 1, self.get(conns["D"])))
                elif self.get(conns["EN"])[1]:
                    todo.append((kind, p, conns, None, self.get(conns["D"])))
            self.clocks = now
            if not todo:
                return
            for kind, p, conns, en, data in todo:
                full = (1 << p["WIDTH"]) - 1
                if kind == "$memwr":
                    mem, words = self.flat.memories[p["MEMID"]], self.mem[p["MEMID"]]
                    if en is None or data[0][1] or en[1]:
                        words.clear()
                        continue
                    at = data[0][0]
                    if en[0] and mem["offset"] <= at < mem["offset"] + mem["size"]:
                        v, x = words.get(at, (0, full))
                        words[at] = (v & ~en[0] | data[1][0] & en[0], x & ~en[0] | data[1][1] & en[0])
                elif en is None:
                    self.put(conns["Q"], 0, full)
                else:
                    self.put(conns["Q"], *data)
            self.v = [v & ~x for v, x in zip(self.v, self.x)] if self.four else self.v
        raise Bad("the clocks do not settle")

    def read(self, name):
        """(value, unknown) of a wire of the top module or below (`u.q`)."""
        return self.get(self.flat.names["\\" + name if name[0] not in "\\$" else name])
