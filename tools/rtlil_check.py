#!/usr/bin/env python3
"""rtlil_check.py: reads the Yosys RTLIL text that `vamsc --emit=rtlil` writes, checks
that it is well formed, and can evaluate it.

Yosys is the real judge of an RTLIL file. This script exists because the test machine
has no Yosys: it re-implements the part of the format the compiler uses, from the
format's own rules, so that a malformed file or a wrong netlist fails a test here.

    rtlil_check.py FILE...                      structural check of each file
    rtlil_check.py --sim "a=1 : clk=1" FILE     evaluate the (top) module step by step and
                                                print the trace the compiled model prints
    rtlil_check.py --suite tests/rtlil --vamsc build/vamsc [--random N]
                                                the test suite: check every golden output
                                                and co-simulate it with `vamsc --emit=exe`
    rtlil_check.py --fuzz N --vamsc build/vamsc [--seed S]
                                                N random designs: emit, check, co-simulate

Structural checks (every one is an error):
  * syntax; names unique within a module; a wire is declared before it is used
  * selects inside the wire; port numbers 1..n without gaps
  * cells: a known internal type with exactly its parameters and ports, port widths
    equal to the WIDTH parameters, A_SIGNED == B_SIGNED; or a module of the same file,
    with ports that exist and fit
  * connect, assign, update, switch/case: both sides the same width
  * in a case, every assign comes before the first switch (RTLIL applies them in that
    order whatever the text says), and no bit is assigned twice in one list
  * sync rules: a known kind, a one-bit signal that exists
  * drivers: every bit has at most one (a cell output, a connect, a process, or the
    environment for an input port)
  * --single-assignment (the discipline of vamsc's emitter): within one case, no bit
    is assigned under two different switches

Evaluation (two-state, zero-delay; see docs/notes/rtlil.md for what it does not model):
a step sets inputs and settles the combinational part: cells, connects and process
temporaries to a fixed point, then the `sync always` updates, one process at a time in
dependency order (so a latch sees a settled enable), until nothing changes. Then it fires the edge-triggered sync rules whose signal changed since the previous
step, commits their updates together, and repeats all of this while any fired. A value RTLIL leaves undefined (a process temporary on a path that does
not assign it, a division by zero) is filled with 0 in one run and 1 in another; the
two traces must agree, which shows no undefined value reaches a signal.

Lines in a test source that steer the suite:
    // cosim: en=1 : clk=1 : clk=0        a stimulus (any number of such lines)
    // cosim: no-random                   only the listed stimuli
    // cosim: reference inputs/flat.v     compare the ports with the compiled model of
                                          this other source (for designs with instances,
                                          which the compiled model does not evaluate)
    // cosim: skip <why>                  structure only
"""
import argparse
import os
import random
import re
import subprocess
import sys
import tempfile

UNARY = {"$not", "$pos", "$neg", "$reduce_and", "$reduce_or", "$reduce_xor", "$reduce_xnor", "$reduce_bool", "$logic_not"}
BINARY = {"$and", "$or", "$xor", "$xnor", "$add", "$sub", "$mul", "$div", "$mod", "$lt", "$le", "$eq", "$ne", "$ge", "$gt",
          "$logic_and", "$logic_or", "$shl", "$shr", "$sshl", "$sshr", "$pow", "$eqx", "$nex", "$divfloor", "$modfloor"}
SYNC_WITH_SIGNAL = {"low", "high", "posedge", "negedge", "edge"}
SYNC_ALONE = {"always", "global", "init"}


class RtlilError(Exception):
    pass


# ---- reading ---------------------------------------------------------------------------------
def tokenize(line, where):
    """Tokens of one line. Identifiers (\\name, $name) run to the next white space, as in
    Yosys's lexer; that is why a select is written with a space: `\\q [3:0]`."""
    out, i, n = [], 0, len(line)
    while i < n:
        c = line[i]
        if c in " \t\r":
            i += 1
        elif c == "#":
            break
        elif c == '"':
            j = i + 1
            while j < n and line[j] != '"':
                j += 2 if line[j] == "\\" else 1
            if j >= n:
                raise RtlilError(f"{where}: unterminated string")
            out.append(line[i:j + 1])
            i = j + 1
        elif c in "\\$":
            j = i
            while j < n and line[j] not in " \t\r":
                j += 1
            out.append(line[i:j])
            i = j
        elif c == "[":
            j = line.find("]", i)
            if j < 0:
                raise RtlilError(f"{where}: `[` without `]`")
            out.append(line[i:j + 1])
            i = j + 1
        elif c in "{},":
            out.append(c)
            i += 1
        else:
            j = i
            while j < n and line[j] not in " \t\r,{}":
                j += 1
            out.append(line[i:j])
            i = j
    return out


class Wire:
    def __init__(self, name, line):
        self.name, self.line = name, line
        self.width, self.dir, self.port, self.attrs = 1, None, 0, {}


class Cell:
    def __init__(self, type_, name, line):
        self.type, self.name, self.line = type_, name, line
        self.params, self.conns = {}, {}


class Case:
    def __init__(self, compare, line):
        self.compare, self.line = compare, line   # no compare value: the default case
        self.actions, self.switches = [], []      # (lhs, rhs, line); Switch
        self.assign_after_switch = None


class Switch:
    def __init__(self, signal, line):
        self.signal, self.line, self.cases = signal, line, []


class Sync:
    def __init__(self, kind, signal, line):
        self.kind, self.signal, self.line, self.updates = kind, signal, line, []


class Process:
    def __init__(self, name, line):
        self.name, self.line = name, line
        self.root, self.syncs = Case([], line), []


class Module:
    def __init__(self, name, line):
        self.name, self.line, self.attrs = name, line, {}
        self.wires, self.cells, self.processes, self.connects = {}, [], [], []
        self.names = {}   # every object of the module, by name


class Parser:
    """Recursive descent over lines. A signal is a list of bits, least significant
    first: 0, 1, "x", or (wire name, bit index)."""

    def __init__(self, text, path):
        self.path = path
        self.lines = []
        for number, line in enumerate(text.split("\n"), 1):
            tokens = tokenize(line, f"{path}:{number}")
            if tokens:
                self.lines.append((number, tokens))
        self.at = 0
        self.modules = {}
        self.module = None

    def fail(self, message, number=None):
        if number is None:
            number = self.lines[min(self.at, len(self.lines) - 1)][0] if self.lines else 0
        raise RtlilError(f"{self.path}:{number}: {message}")

    def peek(self):
        return self.lines[self.at] if self.at < len(self.lines) else (0, ["<end of file>"])

    def take(self):
        line = self.peek()
        self.at += 1
        return line

    def constant(self, token, number):
        m = re.fullmatch(r"(\d+)'(s?)([01xzm-]*)", token)
        if m:
            width, digits = int(m.group(1)), m.group(3)
            if len(digits) > width:
                self.fail(f"constant `{token}` has more digits than its width", number)
            bits = [0 if d == "0" else 1 if d == "1" else "x" for d in reversed(digits)]
            pad = bits[-1] if bits and bits[-1] == "x" else 0
            return bits + [pad] * (width - len(bits))
        if re.fullmatch(r"-?\d+", token):
            value = int(token) & 0xFFFFFFFF
            return [(value >> i) & 1 for i in range(32)]
        return None

    def sigspec(self, tokens, pos, number):
        """Parses one signal starting at tokens[pos]; returns (bits, next position)."""
        if pos >= len(tokens):
            self.fail("a signal is missing", number)
        token = tokens[pos]
        pos += 1
        if token == "{":
            parts = []
            while pos < len(tokens) and tokens[pos] != "}":
                part, pos = self.sigspec(tokens, pos, number)
                parts.append(part)
            if pos >= len(tokens):
                self.fail("`{` without `}`", number)
            bits = [bit for part in reversed(parts) for bit in part]   # the first part is the most significant
            pos += 1
        elif token[0] in "\\$":
            wire = self.module.wires.get(token)
            if wire is None:
                self.fail(f"wire `{token}` is used before it is declared (or never declared)", number)
            bits = [(token, i) for i in range(wire.width)]
        else:
            bits = self.constant(token, number)
            if bits is None:
                self.fail(f"`{token}` is not a signal", number)
        while pos < len(tokens) and tokens[pos].startswith("["):
            m = re.fullmatch(r"\[(\d+)(?::(\d+))?\]", tokens[pos])
            if not m:
                self.fail(f"bad select `{tokens[pos]}`", number)
            hi = int(m.group(1))
            lo = int(m.group(2)) if m.group(2) is not None else hi
            if lo > hi or hi >= len(bits):
                self.fail(f"select `{tokens[pos]}` is outside a signal of {len(bits)} bit(s)", number)
            bits = bits[lo:hi + 1]
            pos += 1
        return bits, pos

    def two_signals(self, tokens, number, what):
        lhs, pos = self.sigspec(tokens, 1, number)
        rhs, pos = self.sigspec(tokens, pos, number)
        if pos != len(tokens):
            self.fail(f"unexpected `{tokens[pos]}` after `{what}`", number)
        return lhs, rhs

    def attribute_value(self, tokens, number):
        if len(tokens) != 3:
            self.fail("expected `attribute <name> <value>`", number)
        if tokens[2].startswith('"'):
            return tokens[2]
        bits = self.constant(tokens[2], number)
        if bits is None:
            self.fail(f"`{tokens[2]}` is not a constant", number)
        return bits

    def declare(self, name, obj, number):
        if name[0] not in "\\$":
            self.fail(f"`{name}` is not an identifier (it must start with `\\` or `$`)", number)
        if name in self.module.names:
            self.fail(f"`{name}` is already the name of another object of module `{self.module.name}`", number)
        self.module.names[name] = obj

    def parse(self):
        attrs = {}
        while self.at < len(self.lines):
            number, t = self.take()
            if t[0] == "autoidx":
                if len(t) != 2 or not t[1].isdigit():
                    self.fail("expected `autoidx <number>`", number)
            elif t[0] == "attribute":
                attrs[t[1] if len(t) > 1 else ""] = self.attribute_value(t, number)
            elif t[0] == "module":
                if len(t) != 2:
                    self.fail("expected `module <name>`", number)
                if t[1] in self.modules:
                    self.fail(f"module `{t[1]}` is defined twice", number)
                self.module = Module(t[1], number)
                self.module.attrs, attrs = attrs, {}
                self.modules[t[1]] = self.module
                self.parse_module()
            else:
                self.fail(f"unexpected `{t[0]}` outside a module", number)
        if attrs:
            self.fail("attribute without an object")
        return self.modules

    def parse_module(self):
        m, attrs = self.module, {}
        while True:
            number, t = self.take()
            key = t[0]
            if key == "end":
                if attrs:
                    self.fail("attribute without an object", number)
                return
            if key == "attribute":
                attrs[t[1] if len(t) > 1 else ""] = self.attribute_value(t, number)
            elif key == "wire":
                wire = Wire(t[-1], number)
                i = 1
                while i < len(t) - 1:
                    opt = t[i]
                    if opt in ("width", "offset", "input", "output", "inout"):
                        if i + 1 >= len(t) - 1 or not t[i + 1].isdigit():
                            self.fail(f"`{opt}` needs a number", number)
                        value = int(t[i + 1])
                        if opt == "width":
                            wire.width = value
                        elif opt != "offset":
                            wire.dir, wire.port = opt, value
                        i += 2
                    elif opt in ("upto", "signed"):
                        i += 1
                    else:
                        self.fail(f"unknown wire option `{opt}`", number)
                if wire.width < 1:
                    self.fail(f"wire `{wire.name}` has width {wire.width}", number)
                wire.attrs, attrs = attrs, {}
                self.declare(wire.name, wire, number)
                m.wires[wire.name] = wire
            elif key == "connect":
                if attrs:
                    self.fail("attribute before `connect`", number)
                lhs, rhs = self.two_signals(t, number, "connect")
                m.connects.append((lhs, rhs, number))
            elif key == "cell":
                if len(t) != 3:
                    self.fail("expected `cell <type> <name>`", number)
                cell = Cell(t[1], t[2], number)
                attrs = {}
                self.declare(cell.name, cell, number)
                self.parse_cell(cell)
                m.cells.append(cell)
            elif key == "process":
                if len(t) != 2:
                    self.fail("expected `process <name>`", number)
                proc = Process(t[1], number)
                attrs = {}
                self.declare(proc.name, proc, number)
                self.parse_process(proc)
                m.processes.append(proc)
            elif key in ("parameter", "memory"):
                self.fail(f"`{key}` in a module is outside the subset this checker reads", number)
            else:
                self.fail(f"unexpected `{key}` in module `{m.name}`", number)

    def parse_cell(self, cell):
        while True:
            number, t = self.take()
            if t[0] == "end":
                return
            if t[0] == "parameter":
                rest = t[1:]
                if rest and rest[0] in ("signed", "real"):
                    rest = rest[1:]
                if len(rest) != 2:
                    self.fail("expected `parameter <name> <value>`", number)
                if rest[0] in cell.params:
                    self.fail(f"parameter `{rest[0]}` is given twice", number)
                if rest[1].startswith('"'):
                    cell.params[rest[0]] = rest[1]
                else:
                    bits = self.constant(rest[1], number)
                    if bits is None or "x" in bits:
                        self.fail(f"parameter value `{rest[1]}` is not a defined constant", number)
                    cell.params[rest[0]] = sum(b << i for i, b in enumerate(bits))
            elif t[0] == "connect":
                if len(t) < 3:
                    self.fail("expected `connect <port> <signal>`", number)
                if t[1] in cell.conns:
                    self.fail(f"port `{t[1]}` is connected twice", number)
                sig, pos = self.sigspec(t, 2, number)
                if pos != len(t):
                    self.fail(f"unexpected `{t[pos]}` after the signal", number)
                cell.conns[t[1]] = sig
            else:
                self.fail(f"unexpected `{t[0]}` in cell `{cell.name}`", number)

    def parse_process(self, proc):
        self.parse_case_body(proc.root)
        while True:
            number, t = self.take()
            if t[0] == "end":
                return
            if t[0] != "sync":
                self.fail(f"unexpected `{t[0]}` in process `{proc.name}`", number)
            if len(t) == 2 and t[1] in SYNC_ALONE:
                sync = Sync(t[1], None, number)
            elif len(t) >= 3 and t[1] in SYNC_WITH_SIGNAL:
                sig, pos = self.sigspec(t, 2, number)
                if pos != len(t):
                    self.fail(f"unexpected `{t[pos]}` after the sync signal", number)
                sync = Sync(t[1], sig, number)
            else:
                self.fail("expected `sync posedge|negedge|edge|high|low <signal>` or `sync always|init|global`", number)
            while self.peek()[1][0] == "update":
                unumber, ut = self.take()
                lhs, rhs = self.two_signals(ut, unumber, "update")
                sync.updates.append((lhs, rhs, unumber))
            proc.syncs.append(sync)

    def parse_case_body(self, case):
        while True:
            number, t = self.peek()
            if t[0] == "assign":
                self.take()
                lhs, rhs = self.two_signals(t, number, "assign")
                if case.switches and case.assign_after_switch is None:
                    case.assign_after_switch = number
                case.actions.append((lhs, rhs, number))
            elif t[0] == "switch":
                self.take()
                sig, pos = self.sigspec(t, 1, number)
                if pos != len(t):
                    self.fail(f"unexpected `{t[pos]}` after the switch signal", number)
                sw = Switch(sig, number)
                while True:
                    cnumber, ct = self.take()
                    if ct[0] == "end":
                        break
                    if ct[0] == "attribute":
                        continue
                    if ct[0] != "case":
                        self.fail(f"unexpected `{ct[0]}` in a switch (expected `case` or `end`)", cnumber)
                    compare, pos = [], 1
                    while pos < len(ct):
                        value, pos = self.sigspec(ct, pos, cnumber)
                        compare.append(value)
                        if pos < len(ct):
                            if ct[pos] != ",":
                                self.fail(f"unexpected `{ct[pos]}` in a case", cnumber)
                            pos += 1
                    arm = Case(compare, cnumber)
                    self.parse_case_body(arm)
                    sw.cases.append(arm)
                case.switches.append(sw)
            elif t[0] == "attribute":
                self.take()
            else:
                return


def parse(text, path="<text>"):
    return Parser(text, path).parse()


# ---- structural checks -------------------------------------------------------------------------
def show(bit):
    return str(bit) if not isinstance(bit, tuple) else (bit[0] if bit[1] == 0 else f"{bit[0]} [{bit[1]}]")


def check(modules, path, single_assignment=False):
    """Returns a list of error messages (empty: well formed)."""
    errors = []

    def err(number, message):
        errors.append(f"{path}:{number}: {message}")

    for m in modules.values():
        drivers = {}   # bit -> [description]

        def drive(bits, who, number):
            for bit in bits:
                if not isinstance(bit, tuple):
                    err(number, f"{who} drives a constant")
                    return
                drivers.setdefault(bit, []).append(f"{who} (line {number})")

        # ports
        ports = sorted((w.port, w.name) for w in m.wires.values() if w.dir)
        if [p for p, _ in ports] != list(range(1, len(ports) + 1)):
            err(m.line, f"module `{m.name}`: port numbers are {[p for p, _ in ports]}, expected 1..{len(ports)}")
        for w in m.wires.values():
            if w.dir == "input":
                drive([(w.name, i) for i in range(w.width)], f"the environment of input port `{w.name}`", w.line)
            init = w.attrs.get("\\init")
            if init is not None and (isinstance(init, str) or len(init) != w.width):
                err(w.line, f"wire `{w.name}`: the init attribute is not a constant of {w.width} bit(s)")

        # cells
        for c in m.cells:
            def port(name, width, output=False):
                sig = c.conns.get("\\" + name)
                if sig is None:
                    err(c.line, f"cell `{c.name}` ({c.type}): port `{name}` is not connected")
                    return
                if width is not None and len(sig) != width:
                    err(c.line, f"cell `{c.name}` ({c.type}): port `{name}` is {len(sig)} bit(s) wide, its parameters say {width}")
                if output:
                    drive(sig, f"output `{name}` of cell `{c.name}`", c.line)

            def params(*names):
                for name in names:
                    if "\\" + name not in c.params:
                        err(c.line, f"cell `{c.name}` ({c.type}): parameter `{name}` is missing")
                for name in c.params:
                    if name[1:] not in names:
                        err(c.line, f"cell `{c.name}` ({c.type}): unexpected parameter `{name[1:]}`")
                values = [c.params.get("\\" + name) for name in names]
                for name, value in zip(names, values):
                    if isinstance(value, str):
                        err(c.line, f"cell `{c.name}` ({c.type}): parameter `{name}` is a string")
                    elif value is not None and name.endswith("_SIGNED") and value not in (0, 1):
                        err(c.line, f"cell `{c.name}` ({c.type}): parameter `{name}` is {value}, expected 0 or 1")
                    elif value is not None and name.endswith("WIDTH") and value < 1:
                        err(c.line, f"cell `{c.name}` ({c.type}): parameter `{name}` is {value}")
                return [v if isinstance(v, int) else None for v in values]

            def only_ports(*names):
                for name in c.conns:
                    if name[1:] not in names:
                        err(c.line, f"cell `{c.name}` ({c.type}): unexpected port `{name[1:]}`")

            if c.type in UNARY:
                _, aw, yw = params("A_SIGNED", "A_WIDTH", "Y_WIDTH")
                only_ports("A", "Y")
                port("A", aw)
                port("Y", yw, True)
            elif c.type in BINARY:
                asg, aw, bsg, bw, yw = params("A_SIGNED", "A_WIDTH", "B_SIGNED", "B_WIDTH", "Y_WIDTH")
                only_ports("A", "B", "Y")
                port("A", aw)
                port("B", bw)
                port("Y", yw, True)
                if c.type not in ("$shl", "$shr", "$sshl", "$sshr", "$pow") and asg is not None and bsg is not None and asg != bsg:
                    err(c.line, f"cell `{c.name}` ({c.type}): A_SIGNED and B_SIGNED differ")
            elif c.type == "$mux":
                (w,) = params("WIDTH")
                only_ports("A", "B", "S", "Y")
                port("A", w)
                port("B", w)
                port("S", 1)
                port("Y", w, True)
            elif c.type.startswith("$"):
                err(c.line, f"cell `{c.name}`: `{c.type}` is not a cell type this checker knows")
            else:
                child = modules.get(c.type)
                if child is None:
                    err(c.line, f"cell `{c.name}`: module `{c.type}` is not defined in this file")
                    continue
                if c.params:
                    err(c.line, f"cell `{c.name}`: parameters on a module instance are outside the subset this checker reads")
                for name, sig in c.conns.items():
                    w = child.wires.get(name)
                    if w is None or not w.dir:
                        err(c.line, f"cell `{c.name}`: module `{c.type}` has no port `{name}`")
                        continue
                    if len(sig) != w.width:
                        err(c.line, f"cell `{c.name}`: port `{name}` is {w.width} bit(s) wide, the connection {len(sig)}")
                    if w.dir == "output":
                        drive(sig, f"output `{name}` of instance `{c.name}`", c.line)

        # connects
        for lhs, rhs, number in m.connects:
            if len(lhs) != len(rhs):
                err(number, f"connect: {len(lhs)} bit(s) on the left, {len(rhs)} on the right")
            drive(lhs, "a connect", number)

        # processes
        for p in m.processes:
            assigned = set()

            def walk(case):
                """Checks one case; returns the bits assigned anywhere inside it."""
                inside, here = set(), set()
                if case.assign_after_switch is not None:
                    err(case.assign_after_switch, f"process `{p.name}`: an assign follows a switch in the same case; RTLIL applies it before the switch")
                for lhs, rhs, number in case.actions:
                    if len(lhs) != len(rhs):
                        err(number, f"assign: {len(lhs)} bit(s) on the left, {len(rhs)} on the right")
                    for bit in lhs:
                        if not isinstance(bit, tuple):
                            err(number, "assign to a constant")
                        elif bit in here:
                            err(number, f"process `{p.name}`: `{show(bit)}` is assigned twice in one case")
                        here.add(bit)
                inside |= here
                under = []
                for sw in case.switches:
                    bits = set()
                    defaults = [i for i, arm in enumerate(sw.cases) if not arm.compare]
                    if len(defaults) > 1 or (defaults and defaults[0] != len(sw.cases) - 1):
                        err(sw.line, f"process `{p.name}`: a switch has a default case that is not its last case")
                    for arm in sw.cases:
                        for value in arm.compare:
                            if len(value) != len(sw.signal):
                                err(arm.line, f"case value of {len(value)} bit(s) for a switch signal of {len(sw.signal)}")
                            if any(isinstance(bit, tuple) for bit in value):
                                err(arm.line, "case value is not a constant")
                        bits |= walk(arm)
                    if single_assignment:
                        for other in under:
                            for bit in sorted(bits & other, key=str):
                                err(sw.line, f"process `{p.name}`: `{show(bit)}` is assigned under two switches of one case")
                    under.append(bits)
                    inside |= bits
                return inside

            assigned |= walk(p.root)
            if not p.syncs and not assigned:
                err(p.line, f"process `{p.name}` does nothing")
            for sync in p.syncs:
                if sync.signal is not None and (len(sync.signal) != 1 or not isinstance(sync.signal[0], tuple)):
                    err(sync.line, f"process `{p.name}`: a sync signal must be one bit of a wire")
                seen = set()
                for lhs, rhs, number in sync.updates:
                    if len(lhs) != len(rhs):
                        err(number, f"update: {len(lhs)} bit(s) on the left, {len(rhs)} on the right")
                    for bit in lhs:
                        if not isinstance(bit, tuple):
                            err(number, "update of a constant")
                        elif bit in seen:
                            err(number, f"process `{p.name}`: `{show(bit)}` is updated twice by one sync rule")
                        seen.add(bit)
                assigned |= {bit for bit in seen if isinstance(bit, tuple)}
            drive(sorted((bit for bit in assigned if isinstance(bit, tuple)), key=str), f"process `{p.name}`", p.line)

        for bit, who in sorted(drivers.items(), key=lambda item: str(item[0])):
            if len(who) > 1:
                err(m.line, f"module `{m.name}`: `{show(bit)}` has {len(who)} drivers: " + "; ".join(who))
    return errors


# ---- evaluation --------------------------------------------------------------------------------
def to_int(bits, signed):
    value = sum(b << i for i, b in enumerate(bits))
    return value - (1 << len(bits)) if signed and bits and bits[-1] else value


def to_bits(value, width):
    return [(value >> i) & 1 for i in range(width)]


class Sim:
    """Evaluates one module. Wires hold 0 or 1 per bit; `fill` is the value given to
    whatever RTLIL leaves undefined. An instance of another module of the file is
    evaluated by a Sim of its own, stepped whenever the instance's inputs are derived."""

    def __init__(self, module, fill, modules=None, depth=0):
        self.m, self.fill = module, fill
        self.children = {}   # instance cell name -> Sim
        for c in module.cells:
            if c.type not in UNARY and c.type not in BINARY and c.type != "$mux":
                child = (modules or {}).get(c.type)
                if child is None or depth > 64:
                    raise RtlilError(f"cannot evaluate module `{module.name}`: cell `{c.name}` is an instance of `{c.type}`")
                self.children[c.name] = Sim(child, fill, modules, depth + 1)
        self.state = {}
        self.stale = True   # a wire changed since derive() last ran to completion
        for w in module.wires.values():
            init = w.attrs.get("\\init")
            for i in range(w.width):
                self.state[(w.name, i)] = init[i] if init is not None and init[i] in (0, 1) else 0
        self.previous = {}   # sync signal bit -> value at the last edge detection
        for p in module.processes:
            for sync in p.syncs:
                if sync.signal is not None:
                    self.previous[sync.signal[0]] = 0
        self.order = self.combinational_order()

    def combinational_order(self):
        """The processes with `sync always` (combinational logic and latches), each
        after the ones whose signals it reads, as the compiled model orders them. A
        latch is then updated only once its enable has settled, so it cannot capture
        what the enable would select for a moment while the inputs ripple through."""
        source = {}   # bit -> the bits it is computed from
        for c in self.m.cells:
            outs = self.outputs(c)
            ins = [bit for name, sig in c.conns.items() if name not in outs for bit in sig if isinstance(bit, tuple)]
            for name in outs:
                for bit in c.conns.get(name, []):
                    source[bit] = ins
        for lhs, rhs, _ in self.m.connects:
            for left, right in zip(lhs, rhs):
                source[left] = [right] if isinstance(right, tuple) else []

        def body_bits(case, reads, targets):
            for lhs, rhs, _ in case.actions:
                targets.update(lhs)
                reads.update(bit for bit in rhs if isinstance(bit, tuple))
            for sw in case.switches:
                reads.update(bit for bit in sw.signal if isinstance(bit, tuple))
                for arm in sw.cases:
                    body_bits(arm, reads, targets)

        comb, owner, starts = [], {}, []
        for p in self.m.processes:
            reads, targets = set(), set()
            body_bits(p.root, reads, targets)
            for bit in targets:
                source[bit] = list(reads)
            always = [sync for sync in p.syncs if sync.kind == "always"]
            if always:
                start = set()
                for sync in always:
                    for lhs, rhs, _ in sync.updates:
                        start.update(bit for bit in rhs if isinstance(bit, tuple))
                        for bit in lhs:
                            owner[bit] = len(comb)
                comb.append(p)
                starts.append(start)
        after = [set() for _ in comb]   # after[i]: processes that must come before i
        for i, start in enumerate(starts):
            seen, stack = set(), list(start)
            while stack:
                bit = stack.pop()
                if bit in seen:
                    continue
                seen.add(bit)
                if bit in owner:
                    if owner[bit] != i:
                        after[i].add(owner[bit])
                    continue
                stack.extend(source.get(bit, []))
        order, placed = [], set()
        while len(order) < len(comb):
            ready = [i for i in range(len(comb)) if i not in placed and after[i] <= placed]
            if not ready:   # a loop between processes: the rest in file order
                ready = [i for i in range(len(comb)) if i not in placed]
            for i in ready:
                order.append(comb[i])
                placed.add(i)
        return order

    def outputs(self, c):
        """The output ports of a cell."""
        child = self.children.get(c.name)
        return ["\\Y"] if child is None else [w.name for w in child.m.wires.values() if w.dir == "output"]

    def instance(self, c):
        """Steps the child with the values on its input ports; copies its outputs out."""
        child = self.children[c.name]
        child.step({name[1:]: to_int(self.value(sig), False) for name, sig in c.conns.items() if child.m.wires[name].dir == "input"})
        changed = False
        for name in self.outputs(c):
            if name in c.conns:
                changed |= self.write(c.conns[name], [child.state[(name, i)] for i in range(child.m.wires[name].width)])
        return changed

    def value(self, sig):
        return [self.state[bit] if isinstance(bit, tuple) else (self.fill if bit == "x" else bit) for bit in sig]

    def write(self, sig, bits):
        changed = False
        for bit, v in zip(sig, bits):
            if self.state[bit] != v:
                self.state[bit] = v
                changed = True
        self.stale |= changed
        return changed

    def cell(self, c):
        p = c.params
        if c.type == "$mux":
            return self.value(c.conns["\\B"] if self.value(c.conns["\\S"])[0] else c.conns["\\A"])
        width = p["\\Y_WIDTH"]
        a = self.value(c.conns["\\A"])
        if c.type in UNARY:
            signed = p["\\A_SIGNED"] == 1
            ia = to_int(a, signed)
            ones = sum(a)
            if c.type == "$not":
                return to_bits(~ia, width)
            if c.type == "$pos":
                return to_bits(ia, width)
            if c.type == "$neg":
                return to_bits(-ia, width)
            flag = {"$reduce_and": ones == len(a), "$reduce_or": ones != 0, "$reduce_bool": ones != 0, "$reduce_xor": ones % 2 == 1,
                    "$reduce_xnor": ones % 2 == 0, "$logic_not": ones == 0}[c.type]
            return to_bits(int(flag), width)
        b = self.value(c.conns["\\B"])
        signed = p["\\A_SIGNED"] == 1 and p["\\B_SIGNED"] == 1
        ia, ib = to_int(a, signed), to_int(b, signed)
        t = c.type
        if t in ("$div", "$mod"):
            if ib == 0:
                return [self.fill] * width   # undefined in Yosys
            q = abs(ia) // abs(ib)            # truncating, like Verilog
            if t == "$div":
                return to_bits(-q if (ia < 0) != (ib < 0) else q, width)
            r = abs(ia) - q * abs(ib)
            return to_bits(-r if ia < 0 else r, width)
        table = {"$and": lambda: ia & ib, "$or": lambda: ia | ib, "$xor": lambda: ia ^ ib, "$xnor": lambda: ~(ia ^ ib),
                 "$add": lambda: ia + ib, "$sub": lambda: ia - ib, "$mul": lambda: ia * ib,
                 "$lt": lambda: int(ia < ib), "$le": lambda: int(ia <= ib), "$eq": lambda: int(ia == ib), "$ne": lambda: int(ia != ib),
                 "$ge": lambda: int(ia >= ib), "$gt": lambda: int(ia > ib),
                 "$logic_and": lambda: int(any(a) and any(b)), "$logic_or": lambda: int(any(a) or any(b))}
        if t not in table:
            raise RtlilError(f"cannot evaluate cell type `{t}`")
        return to_bits(table[t](), width)

    def body(self, p):
        """The case tree of a process: returns {bit: value}. An assign names wires, not
        values at a point in time, so every right-hand side is read from the state."""
        out = {}

        def run(case):
            for lhs, rhs, _ in case.actions:
                for bit, v in zip(lhs, self.value(rhs)):
                    out[bit] = v
            for sw in case.switches:
                selector = self.value(sw.signal)
                for arm in sw.cases:
                    if not arm.compare or any(self.value(value) == selector for value in arm.compare):
                        run(arm)
                        break

        def targets(case, into):
            for lhs, _, _ in case.actions:
                into.update(lhs)
            for sw in case.switches:
                for arm in sw.cases:
                    targets(arm, into)
            return into

        for bit in targets(p.root, set()):
            out[bit] = self.fill   # assigned somewhere in the process, but perhaps not on this path
        run(p.root)
        return out

    def derive(self):
        """Everything that is a function of other wires: cell outputs, connects and the
        temporaries of every process, to a fixed point. Signals updated by a sync rule
        are not touched, so a stale temporary can never be latched."""
        if not self.stale:
            return
        for _ in range(1000):
            changed = False
            for c in self.m.cells:
                changed |= self.instance(c) if c.name in self.children else self.write(c.conns["\\Y"], self.cell(c))
            for lhs, rhs, _ in self.m.connects:
                changed |= self.write(lhs, self.value(rhs))
            for p in self.m.processes:
                temps = self.body(p)
                changed |= self.write(list(temps), list(temps.values()))
            if not changed:
                self.stale = False
                return
        raise RtlilError(f"module `{self.m.name}` does not settle (a combinational loop that oscillates)")

    def settle(self):
        """The combinational processes in dependency order, each updating its signals
        from freshly derived values; repeated until nothing changes."""
        for _ in range(100):
            changed = False
            for p in self.order:
                self.derive()
                for sync in p.syncs:
                    if sync.kind == "always":
                        for lhs, rhs, _ in sync.updates:
                            changed |= self.write(lhs, self.value(rhs))
            self.derive()
            if not changed:
                return
        raise RtlilError(f"module `{self.m.name}` does not settle (its combinational processes feed each other in a loop)")

    def step(self, assignments):
        for name, v in assignments.items():
            wire = self.m.wires.get("\\" + name)
            if wire is None:
                raise RtlilError(f"`{name}` is not a signal of module `{self.m.name}`")
            for i in range(wire.width):
                self.state[(wire.name, i)] = (v >> i) & 1
        self.stale = True
        for _ in range(100):
            self.settle()
            now = {bit: self.state[bit] for bit in self.previous}
            updates = []
            for p in self.m.processes:
                fired = False
                for sync in p.syncs:
                    if sync.signal is None:
                        continue
                    before, after = self.previous[sync.signal[0]], now[sync.signal[0]]
                    fired |= {"posedge": after and not before, "negedge": before and not after, "edge": after != before}.get(sync.kind, False)
                    if sync.kind in ("high", "low", "init", "global"):
                        raise RtlilError(f"cannot evaluate `sync {sync.kind}`")
                if fired:   # the process runs once, whichever of its edges occurred
                    rule = next(s for s in p.syncs if s.signal is not None)
                    for lhs, rhs, _ in rule.updates:
                        updates.append((lhs, self.value(rhs)))
            for lhs, bits in updates:
                self.write(lhs, bits)
            self.previous = now
            if not updates:
                return
        self.settle()   # the compiled model also gives up after 100 passes

    def trace_line(self, index):
        return f"step {index}:" + "".join(f" {w.name[1:]}={self.state[(w.name, 0)]}" for w in self.m.wires.values() if w.name.startswith("\\"))


def parse_steps(text):
    steps = []
    for part in text.split(":"):
        step = {}
        for word in part.split():
            name, _, value = word.partition("=")
            step[name] = int(value, 0) & 1
        steps.append(step)
    return steps


def render_steps(steps):
    return " : ".join(" ".join(f"{k}={v}" for k, v in step.items()) for step in steps).split()


def top_module(modules, name=None):
    if name is not None:
        key = name if name.startswith("\\") else "\\" + name
        if key not in modules:
            raise RtlilError(f"no module `{name}`")
        return modules[key]
    marked = [m for m in modules.values() if "\\top" in m.attrs]
    return marked[0] if marked else list(modules.values())[0]


def simulate(module, steps, modules=None):
    """The trace of `module` under `steps`, as the lines the compiled model prints."""
    traces = []
    for fill in (0, 1):
        sim = Sim(module, fill, modules)
        lines = [f"module {module.name[1:]}"]
        for index, step in enumerate(steps):
            sim.step(step)
            lines.append(sim.trace_line(index))
        traces.append(lines)
    for zero, one in zip(*traces):
        if zero != one:
            raise RtlilError(f"module `{module.name}`: an undefined value reaches a signal:\n    undefined as 0: {zero}\n    undefined as 1: {one}")
    return traces[0]


# ---- the test suite ------------------------------------------------------------------------------
def rtlil_part(golden_text):
    """The compiler's standard output in a golden file (diagnostics follow a marker)."""
    return golden_text.split("--- diagnostics ---")[0]


def random_steps(inputs, seed, count):
    rng = random.Random(seed)
    steps = []
    for _ in range(count):
        step = {}
        for name in inputs:
            if rng.getrandbits(2) == 0:        # each input is rewritten in a quarter of the steps
                step[name[1:]] = rng.getrandbits(1)
        steps.append(step)
    return steps


def only(lines, names):
    """Trace lines cut down to the signals in `names` (the module line is dropped)."""
    out = []
    for line in lines[1:]:
        head, _, rest = line.partition(":")
        out.append(head + ":" + "".join(" " + word for word in rest.split() if word.split("=")[0] in names))
    return out


def cosimulate(vamsc, source, modules, tmp, stimuli_for, reference=None):
    """Builds the compiled model of `source` and compares its trace with the RTLIL's for
    every stimulus `stimuli_for(top module)` yields. With `reference` (another source
    with a module of the same ports), the compiled model is built from that one instead
    and only the ports are compared: this is how a design with instances, which the
    compiled model does not evaluate, is checked against a flat description of itself.
    Returns (sequences run, failure or None)."""
    exe = os.path.join(tmp, "model")
    built = subprocess.run([vamsc, reference or source, "--emit=exe", "--cycle-model", "-o", exe], capture_output=True, text=True)
    if built.returncode != 0:
        return 0, f"{reference or source}: `vamsc --emit=exe` failed:\n{built.stderr}"
    first = subprocess.run([exe], capture_output=True, text=True).stdout.split("\n")[0]
    count = 0
    try:
        module = top_module(modules, None if reference else first[len("module "):])
        ports = {w.name[1:] for w in module.wires.values() if w.dir}
        for steps in stimuli_for(module):
            ran = subprocess.run([exe] + render_steps(steps), capture_output=True, text=True)
            want = ran.stdout.rstrip("\n").split("\n")
            got = simulate(module, steps, modules)
            if reference:
                want, got = only(want, ports), only(got, ports)
            count += 1
            if ran.returncode != 0 or want != got:
                diff = next((f"\n    compiled model: {w}\n    RTLIL:          {g}" for w, g in zip(want, got) if w != g), f" (exit status {ran.returncode})")
                return count, f"{source}: the RTLIL and the compiled model disagree for `{' '.join(render_steps(steps))}`:{diff}"
    except RtlilError as e:
        return count, f"{source}: {e}"
    return count, None


def run_suite(args):
    failures, checked, refused, cosimulated, sequences, references, skipped = [], 0, 0, 0, 0, 0, []
    have_cc = subprocess.run("cc --version", shell=True, capture_output=True).returncode == 0
    names = sorted(n for n in os.listdir(args.suite) if n.endswith(".out.golden"))
    with tempfile.TemporaryDirectory(prefix="vamsc-rtlil-") as tmp:
        for name in names:
            path = os.path.join(args.suite, name)
            text = rtlil_part(open(path).read())
            if not text.strip():
                refused += 1          # a refusal: diagnostics only, and no RTLIL was written
                continue
            try:
                modules = parse(text, path)
                errors = check(modules, path, single_assignment=True)
            except RtlilError as e:
                errors = [str(e)]
            checked += 1
            if errors:
                failures += errors
                continue
            stem = os.path.join(args.suite, name[:-len(".out.golden")])
            source = next((stem + ext for ext in (".v", ".vams") if os.path.exists(stem + ext)), None)
            if not args.vamsc or source is None:
                continue
            directives = [d.strip() for d in re.findall(r"^// cosim:(.*)$", open(source).read(), re.M)]
            skip = [d[4:].strip() for d in directives if d.startswith("skip")]
            if skip or not have_cc:
                skipped.append(f"{name}: " + (skip[0] if skip else "no C compiler driver (`cc`) to link the compiled model with"))
                continue
            reference = next((os.path.join(args.suite, d.split()[1]) for d in directives if d.startswith("reference ")), None)
            listed = [parse_steps(d) for d in directives if d != "no-random" and not d.startswith("reference ")]

            def stimuli(module):
                yield from listed
                if "no-random" not in directives:
                    inputs = [w.name for w in module.wires.values() if w.dir == "input"]
                    yield from (random_steps(inputs, seed, 48) for seed in range(args.random))

            count, failure = cosimulate(args.vamsc, source, modules, tmp, stimuli, reference)
            references += reference is not None
            sequences += count
            cosimulated += 1
            if failure:
                failures.append(failure)
    for line in skipped:
        print(f"rtlil_check: not co-simulated: {line}")
    for failure in failures:
        print(f"FAIL  {failure}")
    print(f"rtlil_check: {checked} RTLIL file(s) well formed, {refused} refusal(s) wrote no RTLIL, "
          f"{cosimulated} co-simulated with the compiled model over {sequences} stimulus sequence(s)"
          + (f" ({references} against a flat reference)" if references else "") + (f", {len(failures)} FAILED" if failures else ""))
    if checked == 0:
        print("FAIL  no golden RTLIL found in " + args.suite)
        return 1
    return 1 if failures else 0


# ---- random designs ------------------------------------------------------------------------------
def random_design(rng, name):
    """A random digital module in the subset vamsc accepts, built so that the compiled
    model and a netlist must agree on it: no combinational loops, no read of a signal in
    the combinational process that assigns it before an unconditional assignment, and
    no clocked process reading a register another clocked process assigns with `=`
    (those are races, or cases where the compiled model lags by a pass)."""
    inputs = ["a", "b", "c", "d"]
    constants = ["0", "1", "1", "2", "3", "4", "5", "7", "255", "65536", "2147483647"]
    binary = ["+", "-", "*", "/", "%", "<", "<=", ">", ">=", "==", "!=", "&&", "||", "&", "|", "^"]

    def expr(depth, readable):
        if depth == 0 or rng.random() < 0.25:
            return rng.choice(readable) if rng.random() < 0.75 else rng.choice(constants)
        kind = rng.random()
        if kind < 0.18:
            return f"({rng.choice(['-', '!', '~'])}{expr(depth - 1, readable)})"
        if kind < 0.28:
            return f"({expr(depth - 1, readable)} ? {expr(depth - 1, readable)} : {expr(depth - 1, readable)})"
        return f"({expr(depth - 1, readable)} {rng.choice(binary)} {expr(depth - 1, readable)})"

    def statement(depth, targets, readable, pad):
        """targets: [(reg, how)] with how in "=", "<=", "both"."""
        kind = rng.random()
        if depth > 0 and kind < 0.4:
            text = f"{pad}if ({expr(2, readable)})\n" + statement(depth - 1, targets, readable, pad + "  ")
            if rng.random() < 0.6:
                text += f"{pad}else\n" + statement(depth - 1, targets, readable, pad + "  ")
            return text
        if depth > 0 and kind < 0.6:
            return f"{pad}begin\n" + "".join(statement(depth - 1, targets, readable, pad + "  ") for _ in range(rng.randint(2, 3))) + f"{pad}end\n"
        reg, how = rng.choice(targets)
        op = rng.choice(["=", "<="]) if how == "both" else how
        return f"{pad}{reg} {op} {expr(2, readable)};\n"

    regs, body, state, combinational, initial = [], [], [], [], []
    plans = []
    for p in range(rng.randint(1, 3)):          # clocked processes and the registers each owns
        owned = []
        for k in range(rng.randint(1, 3)):
            reg = f"r{p}{k}"
            owned.append((reg, rng.choice(["<=", "<=", "=", "both"])))
            regs.append(reg)
            if rng.random() < 0.4:
                initial.append(f"    {reg} = {rng.getrandbits(1)};\n")
        plans.append(owned)
    shared = [reg for owned in plans for reg, how in owned if how == "<="]   # any process may read these
    state = [reg for owned in plans for reg, _ in owned]
    for index in range(rng.randint(1, 4)):       # combinational signals, each reading only earlier ones
        readable = inputs + state + combinational
        if rng.random() < 0.6:
            wire = f"w{index}"
            body.append(f"  wire {wire};\n  assign {wire} = {expr(3, readable)};\n")
            combinational.append(wire)
        else:
            owned = [f"l{index}{k}" for k in range(rng.randint(1, 2))]
            regs += owned
            defaults = [reg for reg in owned if rng.random() < 0.6]      # the others may latch
            text = "  always @* begin\n" + "".join(f"    {reg} = {expr(2, readable)};\n" for reg in defaults)
            for _ in range(rng.randint(1, 2)):
                text += statement(2, [(reg, "=") for reg in owned], readable + defaults, "    ")
            body.append(text + "  end\n")
            combinational += owned
    for owned in plans:
        readable = inputs + combinational + shared + [reg for reg, _ in owned]
        code = "".join(statement(3, owned, readable, "      ") for _ in range(rng.randint(1, 3)))
        style = rng.random()
        if style < 0.3:
            reset = "".join(f"      {reg} {'=' if how == '=' else '<='} {rng.getrandbits(1)};\n" for reg, how in owned)
            body.append(f"  always @(posedge clk or posedge rst) begin\n    if (rst) begin\n{reset}    end else begin\n{code}    end\n  end\n")
        else:
            body.append(f"  always @({'posedge' if style < 0.8 else 'negedge'} clk) begin\n    begin\n{code}    end\n  end\n")
    text = f"module {name}(clk, rst, {', '.join(inputs)}, y);\n  input clk, rst, {', '.join(inputs)};\n  output y;\n"
    text += f"  reg {', '.join(regs)};\n" + "".join(body)
    text += f"  assign y = {expr(2, inputs + state + combinational)};\n"
    if initial:
        text += "  initial begin\n" + "".join(initial) + "  end\n"
    return text + "endmodule\n"


def run_fuzz(args):
    if subprocess.run("cc --version", shell=True, capture_output=True).returncode != 0:
        print("rtlil_check: random designs skipped: no C compiler driver (`cc`) to link the compiled model with")
        return 0
    sequences = 0
    with tempfile.TemporaryDirectory(prefix="vamsc-rtlil-") as tmp:
        for index in range(args.fuzz):
            seed = args.seed + index
            source = os.path.join(tmp, f"fuzz{seed}.v")
            text = random_design(random.Random(seed), f"fuzz{seed}")
            with open(source, "w") as f:
                f.write(text)
            emitted = subprocess.run([args.vamsc, source, "--emit=rtlil"], capture_output=True, text=True)
            failure = None
            if emitted.returncode != 0:
                failure = f"`vamsc --emit=rtlil` failed:\n{emitted.stderr}"
            else:
                try:
                    modules = parse(emitted.stdout, source)
                    errors = check(modules, source, single_assignment=True)
                    if errors:
                        failure = "\n".join(errors)
                    else:
                        count, failure = cosimulate(args.vamsc, source, modules, tmp,
                                                    lambda m: (random_steps([w.name for w in m.wires.values() if w.dir == "input"], s, 64) for s in range(2)))
                        sequences += count
                except RtlilError as e:
                    failure = str(e)
            if failure:
                print(f"FAIL  random design, seed {seed}: {failure}\n--- source ---\n{text}")
                return 1
    print(f"rtlil_check: {args.fuzz} random design(s) (seeds {args.seed}..{args.seed + args.fuzz - 1}) well formed and "
          f"equal to the compiled model over {sequences} stimulus sequence(s)")
    return 0


def main():
    sys.setrecursionlimit(20000)   # a case tree is as deep as the `if`s of its source
    ap = argparse.ArgumentParser(description="Check and evaluate the RTLIL written by `vamsc --emit=rtlil`.")
    ap.add_argument("files", nargs="*")
    ap.add_argument("--single-assignment", action="store_true", help="also require that no bit is assigned under two switches of one case")
    ap.add_argument("--sim", metavar="STEPS", help='evaluate: steps separated by `:`, e.g. "en=1 : clk=1 : clk=0"')
    ap.add_argument("--top", help="module to evaluate (default: the one with the `top` attribute, else the first)")
    ap.add_argument("--suite", metavar="DIR", help="check every *.out.golden in DIR")
    ap.add_argument("--vamsc", help="with --suite: the compiler, to co-simulate each golden with `--emit=exe`")
    ap.add_argument("--random", type=int, default=8, help="with --suite: random stimulus sequences per design (default 8)")
    ap.add_argument("--fuzz", type=int, metavar="N", help="generate N random designs and co-simulate each (needs --vamsc)")
    ap.add_argument("--seed", type=int, default=1, help="with --fuzz: the first seed (default 1)")
    ap.add_argument("--print-design", type=int, metavar="SEED", help="print the random design of this seed and stop")
    args = ap.parse_args()
    if args.print_design is not None:
        print(random_design(random.Random(args.print_design), f"fuzz{args.print_design}"), end="")
        return 0
    if args.suite or args.fuzz:
        if args.fuzz and not args.vamsc:
            ap.error("--fuzz needs --vamsc")
        status = run_suite(args) if args.suite else 0
        return status or (run_fuzz(args) if args.fuzz else 0)
    if not args.files:
        ap.error("no input file")
    status = 0
    for path in args.files:
        try:
            modules = parse(rtlil_part(open(path).read()), path)
            if not modules:
                raise RtlilError(f"{path}: no module")
            errors = check(modules, path, args.single_assignment)
            for e in errors:
                print(e)
            if errors:
                status = 1
            elif args.sim is not None:
                print("\n".join(simulate(top_module(modules, args.top), parse_steps(args.sim), modules)))
            else:
                print(f"{path}: {len(modules)} module(s) well formed")
        except RtlilError as e:
            print(e)
            status = 1
    return status


if __name__ == "__main__":
    sys.exit(main())
