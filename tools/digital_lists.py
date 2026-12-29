#!/usr/bin/env python3
"""Random designs around logic whose event list does not name all that it reads (tools/digital_fuzz.py --kind lists).

    tools/digital_lists.py SEED

`always @(cfg) u = cfg + a;` keeps what `a` was when `cfg` last changed: at time 0 and never again, seldom, when a register of the design
changes, or when other such logic does. An x it took must stay, a new value of `a` must not come through, and a change of `cfg` and back within a
time step wakes it. Read by outputs, registers, memories, other logic and prints; one or several instances; now and then a dump, or a `force` that never runs.
"""
import random
import sys


def source(seed):
    r = random.Random(seed * 6151 + 5)
    p = r.choice
    w, wait, edge = p([4, 8, 16, 33]), p(["", "", "#2 "]), lambda: p(["posedge clk"] * 3 + ["negedge clk"])
    s = f"""module dut(input clk, input rst, input [7:0] cfg, input [7:0] d, output [{w - 1}:0] q, output [7:0] q2);
  parameter P = 0;
  reg [{w - 1}:0] a, b, never, keep; reg [15:0] m [0:3]; reg [3:0] rare; reg [7:0] cnt;
  always @(posedge clk) if (rst) begin cnt <= 0; rare <= 0; end
    else begin cnt <= cnt + 1; if (cnt[{p([1, 2, 4])}:0] == 1) rare <= rare + {p([1, 3])}; end
  always @({edge()}) if (rst) a <= {wait}{p(['P + 5', 'd'])}; else a <= {wait}{p(['a + d', '{a, a[1] ^ a[0]}', 'a ^ b'])};
  always @({edge()}) {p(['if (rst) b <= 1; else ', ''])}b <= {p(['', wait])}{p(['a + 1', 'a ^ cnt', 'b + a'])};
  function [{w - 1}:0] f(input [7:0] x); f = x + a{p([' ^ b', '', ' ^ m[1]'])}; endfunction
"""
    logic = []
    for i in range(r.randrange(1, 5)):
        # (a wait for part of a variable is an event, and what a `<= #d` beside it leaves to the event queue comes later than that)
        t, n = p(["cfg", "cfg", "rare", "rare or cfg", "d"] + ["a[0]", "cnt[2]"] * (not wait) + logic[-1:]), f"u{i}"
        e = p(["a", "b", "a + b", "f(cfg)", "f(cnt)", "never", "{a[0], b[2:0]}"])
        s += f"  reg [{w - 1}:0] {n}; always @({t}) " + p([f"{n} = {e};", f"{n} = {t.split()[0]} + {e};", f"if (rare[0]) {n} = {e};",
                                                          f"begin {n} = {e}; if (d[0]) {n} = {n} + 1; end"]) + "\n"
        logic.append(n)
    if r.random() < .5:
        s += f"  always @({edge()}) never <= {logic[0]};\n"
    if r.random() < .5:
        s += "  integer k; initial for (k = 0; k < 4; k = k + 1) m[k] = k;\n"
    s += f"  always @({edge()}) m[cnt[1:0]] <= {p(logic)};\n  always @({edge()}) keep <= {p(logic)} ^ {p(['a', 'b', 'cnt'])};\n"
    s += f"  wire [{w - 1}:0] w0 = {p(logic)} {p('+^&|')} {p(logic + ['a'])};\n"
    s += f"  wire [7:0] w1; assign w1 = {p(['rare[0] ? ' + p(logic) + ' : a', 'm[cfg[1:0]]', 'w0 + cnt', p(logic)])};\n"
    if r.random() < .3:
        s += f"  always @(posedge clk) if (cnt == 9) $display(\"p %0t %h\", $time, {p(logic + ['w0'])});\n"
    s += f"  assign q = {' ^ '.join(sorted({p(logic), p(logic + ['w0', 'keep', 'a', 'b'])}))};\n"
    s += f"  assign q2 = {p(['w1', 'w1 ^ ' + logic[-1], 'm[cnt[1:0]]', 'cnt'])};\nendmodule\n"
    n = p([1, 1, 2, 5])
    show = f'$display("%0t %b %b %b", $time, q[0], q[{n - 1}], q2[0]);'
    s += f"""module top;
  reg clk, rst; reg [7:0] cfg, d; wire [{w - 1}:0] q [0:{n - 1}]; wire [7:0] q2 [0:{n - 1}]; integer i;
  genvar g; generate for (g = 0; g < {n}; g = g + 1) begin : u dut #(.P(g * {p([0, 3])})) x(clk, rst, cfg, d, q[g], q2[g]); end endgenerate
  initial begin
    {'$dumpfile("d.vcd"); $dumpvars; ' if r.random() < .2 else ''}clk = 0; rst = 1; {p(['', '', '#7 '])}cfg = 3; d = 1;
    repeat (3) begin #5 clk = 1; #5 clk = 0; end
    #1 {show}
    rst = 0;
"""
    if r.random() < .3:
        s += "    if ($test$plusargs(\"force\")) force u[0].x.rare = 0;\n"
    for _ in range(r.randrange(2, 6)):
        then = p(["", "", "d = d + 3;", "if (i == 7) cfg = cfg + 1;", show if r.random() < .3 else ""])
        t = p([3, 5])
        s += f"    for (i = 0; i < {p([1, 7, 70, 150])}; i = i + 1) begin #{t} clk = 1; {then if p([0, 1]) else ''} #{t} clk = 0; {then} end\n    #1 {show}\n    "
        s += p(["", "", "cfg = cfg + 1; #1 " + show, "cfg = cfg + 1;", "cfg = cfg + 1; cfg = cfg - 1;", "d = 200;", "rst = 1; #1 rst = 0;"]) + "\n"
    return s + "    $finish;\n  end\nendmodule\n"


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
