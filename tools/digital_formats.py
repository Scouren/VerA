#!/usr/bin/env python3
"""A design that prints: every task of the $display family, with random formats and values, and what IEEE 1364-2005 17.1 and
17.2.3 say that it prints (tools/digital_fuzz.py --kind formats).

    tools/digital_formats.py SEED      the design; what it must print goes to the standard error

Each call is in a loop and prints other values every time, since a call is read once and then printed from what was read.
Field widths are not of the standard: `%8h` takes at least 8 characters, `%08h` fills with zeros (between the sign and the digits).
`-` is refused but for reals; in a format that a variable holds, `%-8h` stands at the left, `%-08h` there without the zeros of
the value.
"""
import random
import sys

import verilog_model as vm

TEXTS = ["", " ", "a=", "[", "] ", ", ", "%%", "\\n", "\\t", "0x", "sum is ", "\\\"", "\\\\", "100%% of it: "]
STEPS = 7


def characters(b, natural):
    """%s: eight bits each, x and z as 0, no NULs at the front; blanks for those within."""
    b = [c if c in "01" else "0" for c in b] + ["0"] * (-len(b) % 8)
    s = "".join(chr(vm.num(b[i:i + 8])) for i in range(len(b) - 8, -1, -8)).lstrip("\0").replace("\0", " ")
    return s, natural


def held(line):
    """A line that went through a variable: see characters()."""
    return line.lstrip("\0").replace("\0", " ")


class Conversion:
    """`%-08h`: its text, and how it shows a value."""
    def __init__(self, r, letter, flags=False):
        self.letter = letter
        self.left, self.zero = r.random() < 0.15 and (flags or letter in "efg"), r.random() < 0.3
        self.width = r.choice([None] * 6 + [1, 2, 5, 8, 12, 24, 25, 40, 100])
        if letter in "cv":
            self.left, self.zero, self.width = False, False, None
        elif letter in "efg":
            self.left, self.zero = self.left and not self.zero, self.zero and self.width is not None
        self.shown = r.choice([letter, letter.upper()]) if letter in "dhobxs" else letter

    def text(self):
        return "%" + "-" * self.left + "0" * self.zero + ("" if self.width is None else str(self.width)) + self.shown

    def field(self, s, natural=0, zeros=False):
        width = self.width if self.width is not None else 0 if self.zero else natural
        if self.left:
            return s.ljust(width)
        if not zeros:
            return s.rjust(width)
        sign = s[:s.startswith("-")]
        return sign + s[len(sign):].rjust(width - len(sign), "0")

    def show(self, value):
        zeros = self.zero and self.width is not None and not self.left
        if value.real is not None:
            return self.text() % value.real
        b, letter = value.bits, self.letter
        if letter == "c":
            return chr(vm.num([c if c in "01" else "0" for c in (b + ["0"] * 8)[:8]]))
        if letter == "s":
            return self.field(*characters(b, (len(b) + 7) // 8))
        if letter == "d":
            return self.field(vm.fmt(b, "d", value.signed, True), len(vm.fmt(["0"] * len(b), "d", value.signed, False)), zeros)
        return self.field(vm.fmt(b, "h" if letter == "x" else letter, False, self.zero and not zeros), 0, zeros)


class Value:
    def __init__(self, bits=None, signed=False, real=None):
        self.bits, self.signed, self.real = bits, signed, real


class Formats:
    def __init__(self, seed):
        self.r, self.g = random.Random(seed), vm.Gen(seed)
        self.vars = [(f"v{i}", self.g.width(), self.r.random() < 0.4) for i in range(self.r.randrange(4, 9))]
        self.names = [("n0", 8 * self.r.randrange(1, 9)), ("n1", 8 * self.r.randrange(9, 30))]
        self.steps = [self.values() for _ in range(STEPS)]

    def values(self):
        """What every variable holds in one round of the loop."""
        r, now = self.r, {}
        for name, w, signed in self.vars:
            now[name] = Value(self.g.bits(w), signed)
        for name, w in self.names:
            s = "".join(r.choice("abcXYZ 019_+") for _ in range(r.randrange(0, w // 8 + 1)))
            now[name] = Value(vm.vec(int.from_bytes(s.encode(), "big"), w))
        now["f"] = Value(real=r.choice([0.0, 1.0, -2.5, 1e30, 3.25e-9, 0.1, r.uniform(-1e4, 1e4)]))
        return now

    def operand(self, letter):
        """The text of an expression, and its value from those of the variables."""
        r = self.r
        if letter in "efg":
            return "f", lambda now: now["f"]
        if letter in "sc":
            name = r.choice(self.names)[0]
            return name, lambda now: now[name]
        name, w, signed = r.choice(self.vars)
        way = r.random()
        if way < 0.6:
            return name, lambda now: now[name]
        lo = r.randrange(w)
        hi = r.randrange(lo, w)
        if way < 0.75 and w > 1:
            return f"{name}[{hi}:{lo}]", lambda now: Value(now[name].bits[lo:hi + 1])
        if way < 0.8 and w > 1:
            return f"{name}[{lo}]", lambda now: Value(now[name].bits[lo:lo + 1])
        if way < 0.9:
            other = r.choice(self.vars)[0]
            return f"{{{name}, {other}}}", lambda now: Value(now[other].bits + now[name].bits)
        if way < 0.95:
            text, bits = r.choice([("-3", vm.vec(-3, 32)), ("8'hxz", ["z"] * 4 + ["x"] * 4), ("12'o07x1", list("100xxx111000"))])
            return text, lambda now: Value(bits, text == "-3")
        return f"$signed({name})", lambda now: Value(now[name].bits, True)

    def format(self, flags=False):
        """A format string with its operands: their texts, and a function that makes the line. `flags`: `-` is taken."""
        r, text, operands, parts = self.r, "", [], []
        for _ in range(r.randrange(1, 6)):
            piece = r.choice(TEXTS)
            text += piece
            plain = piece.replace("%%", "%").encode().decode("unicode_escape")
            parts.append(lambda now, plain=plain: plain)
            if r.random() < 0.05:
                text += "%m"
                parts.append(lambda now: "top")
            c = Conversion(r, r.choice("ddddhhhbbboxscfeg"), flags)
            operand, value = self.operand(c.letter)
            text += c.text()
            operands.append(operand)
            parts.append(lambda now, c=c, value=value: c.show(value(now)))
        return f'"{text}"', operands, lambda now: "".join(p(now) for p in parts)

    def arguments(self, radix, onlyFormat=False):
        """The argument list of a task whose operands without a format are shown in `radix`."""
        r, texts, parts = self.r, [], []
        for _ in range(1 if onlyFormat else r.randrange(1, 4)):
            if onlyFormat or r.random() < 0.7:
                text, operands, line = self.format()
                texts += [text] + operands
                parts.append(line)
            elif r.random() < 0.2 and texts:
                texts.append("")
                parts.append(lambda now: " ")
            else:
                c = Conversion(r, radix)
                c.left, c.zero, c.width = False, False, None
                operand, value = self.operand("d")
                texts.append(operand)
                parts.append(lambda now, c=c, value=value: c.show(value(now)))
        if texts[-1] == "":
            texts.pop(), parts.pop()
        return ", ".join(texts), lambda now: "".join(p(now) for p in parts)

    def call(self):
        """A statement; what it prints at once, and at the end of the time step."""
        r = self.r
        radix = r.choice("ddhbo")
        suffix = "" if radix == "d" else radix
        way = r.random()
        fd = r.choice(["1, ", "32'h8000_0001, "]) if r.random() < 0.2 else ""
        f = "f" if fd else ""
        if way < 0.08:      # with a format that is no constant
            text, operands, line = self.format(True)
            return f'form = {text}; $sformat({", ".join(["into", "form"] + operands)}); $display("%0s", into);', lambda now: held(line(now)) + "\n", None
        if way < 0.15:      # into a variable, wide enough
            text, line = self.arguments("d", True)
            return f'$sformat(into, {text}); $display("%0s", into);', lambda now: held(line(now)) + "\n", None
        text, line = self.arguments(radix)
        if way < 0.25:
            return f'$swrite{suffix}(into, {text}); $display("%0s", into);', lambda now: held(line(now)) + "\n", None
        if way < 0.35:
            return f"${f}strobe{suffix}({fd}{text});", None, lambda now: line(now) + "\n"
        if way < 0.5:
            return f"${f}write{suffix}({fd}{text});", line, None
        if way < 0.6:       # an operand prints, too, with the call that is under way
            return f'$display{suffix}("%0d", deep(3), {text});', lambda now: "<1 0><2 1><3 2>3" + line(now) + "\n", None
        return f"${f}display{suffix}({fd}{text});", lambda now: line(now) + "\n", None

    def program(self):
        calls = [self.call() for _ in range(self.r.randrange(6, 14))]
        o = ["module top;", "  integer i;", "  real f;", "  reg [131071:0] into;", "  reg [1599:0] form;"]
        o += [f"  reg {'signed ' * s}[{w - 1}:0] {n};" for n, w, s in self.vars] + [f"  reg [{w - 1}:0] {n};" for n, w in self.names]
        o += ["  function automatic integer deep(input integer n);", "    begin", "      deep = n;",
              '      if (n > 0) $write("<%0d %0d>", n, deep(n - 1));', "    end", "  endfunction",
              f"  initial for (i = 0; i < {STEPS}; i = i + 1) begin", "    case (i)"]
        for i, now in enumerate(self.steps):
            sets = [f"{n} = {v.real!r};" if v.real is not None else f"{n} = {len(v.bits)}'b{vm.bits_text(v.bits)};" for n, v in now.items()]
            o.append(f"      {i}: begin {' '.join(sets)} end")
        o += ["    endcase"] + ["    " + c[0] for c in calls] + ["    #1;", "  end", "endmodule"]
        want = ""
        for now in self.steps:
            want += "".join(c[1](now) for c in calls if c[1]) + "".join(c[2](now) for c in calls if c[2])
        return "\n".join(o) + "\n", want


if __name__ == "__main__":
    source, want = Formats(int(sys.argv[1])).program()
    sys.stdout.write(source)
    sys.stderr.write(want)
