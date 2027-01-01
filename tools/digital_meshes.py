#!/usr/bin/env python3
"""Grids of instances that are wired to their neighbours (tools/digital_fuzz.py --kind meshes).

    tools/digital_meshes.py SEED

Such a design is one component, and a compiled program has one function for the instances that are equal
(src/backend/digital_flow_twins.cpp), with a table of where each has its variables. So here a random cell
stands in a grid: it reads registers of the cells around it, memories of its own, values wider than a word,
inputs, logic that goes through a row of cells in the same cycle, and parameters that say where it stands.
Cells at the border have other neighbours, and some instances another constant. Registers begin unknown or
known; the bench makes inputs unknown for a while, resets in the middle, and looks at any cell.
"""
import random
import sys


def source(seed):
    r = random.Random(seed)
    W = r.choice([4, 8, 13, 16, 32, 33, 64, 70, 130])
    nx, ny = r.randint(2, 6), r.randint(1, 4)
    torus = r.random() < 0.4
    clocks = r.choice([1, 1, 1, 2])
    names = ["a", "b", "c", "n", "e", "s", "w", "d"]
    num = lambda w: "%d'h%x" % (w, r.getrandbits(w))

    def expr(depth, comb=False):
        if depth == 0 or r.random() < 0.15:
            k = r.random()
            if k < 0.62:
                return r.choice(names + (["thru"] if comb else []))
            if k < 0.72:
                return r.choice(["X", "Y", "X + Y * 7", "SEED", "(X ^ Y)"])
            if k < 0.82:
                return num(W)
            if k < 0.9:
                return "m[%s]" % r.choice(["a[1:0]", "b[2:0]", "n[1:0]", "{1'b0, e[1:0]}"])
            return "{%s}" % ", ".join("%s[%d]" % (r.choice(names), r.randrange(W)) for _ in range(r.randint(1, 5)))
        x, y = expr(depth - 1, comb), expr(depth - 1, comb)
        k = r.randrange(15)
        if k < 7:
            return "(%s %s %s)" % (x, r.choice(["+", "-", "^", "&", "|", "~^", "*"]), y)
        if k < 9:
            return "(%s ? %s : %s)" % (cond(depth - 1, comb), x, y)
        if k == 9:
            return "(%s %s %s)" % (x, r.choice(["<<", ">>"]), r.choice(["X", "1", "b[2:0]", "3"]))
        if k == 10:
            return "{%s[%d:0], %s[%d:%d]}" % (r.choice(names), W // 2 - 1, r.choice(names), W - 1, W // 2)
        if k == 11:
            return "(~%s)" % x
        if k == 12:
            return "{%d{%s[%d]}}" % (r.randint(1, 4), r.choice(names), r.randrange(W))
        return "sub_%d" % r.randrange(2)

    def cond(depth, comb=False):
        k = r.randrange(6)
        x, y = expr(max(depth, 0), comb), expr(max(depth - 1, 0), comb)
        if k < 3:
            return "(%s %s %s)" % (x, r.choice(["<", ">", "==", "!=", ">=", "<=", "==="]), r.choice([y, "X", "Y", "SEED", num(W)]))
        if k == 3:
            return "(%s%s)" % (r.choice(["^", "|", "&"]), r.choice(names))
        return "%s[%d]" % (r.choice(names), r.randrange(W))

    def body(regs):
        out = []
        for q in regs:
            k = r.randrange(6)
            if k < 2:
                out.append("%s <= %s;" % (q, expr(2)))
            elif k == 2:
                out.append("if (%s) %s <= %s;" % (cond(1), q, expr(2)))
            elif k == 3:
                out.append("if (%s) %s <= %s; else if (%s) %s <= %s;" % (cond(1), q, expr(1), cond(0), q, expr(1)))
            elif k == 4:
                labels = "; ".join("%d: %s <= %s" % (i, q, expr(1)) for i in range(r.randint(1, 3)))
                out.append("case (%s[1:0]) %s; default: %s endcase" % (r.choice(names), labels, r.choice([";", "%s <= %s;" % (q, expr(1))])))
            else:
                out.append("%s[%d] <= %s; if (%s) %s[b[1:0]] <= %s;" % (q, r.randrange(W), cond(0), cond(0), q, cond(0)))
        return out
    reset = r.random() < 0.8
    resets = [q for q in "abc" if r.random() < 0.8]
    known = r.random() < 0.4
    mem_when = cond(1)
    mem = "if (%s) m[%s] <= %s;" % (mem_when, r.choice(["a[2:0]", "c[1:0]", "{1'b0, b[1:0]}"]), expr(1))
    first = body(["a", "b"]) + [mem]
    second = body(["c"])
    r.shuffle(first)
    clk2 = "clk2" if clocks == 2 else "clk"
    start = "initial begin %s for (i = 0; i < 8; i = i + 1) m[i] = i * 3 + X; end" % ("a = X; b = Y + 1; c = 0;" if known else "")
    rst = "if (rst) begin %s end else " % " ".join("%s <= %s;" % (q, r.choice(["0", "X", "Y * 5 + 1", num(W)])) for q in resets if q != "c") if reset and resets else ""
    rst_c = "if (rst) c <= 3; else " if reset and "c" in resets else ""   # (one block writes it: no race)
    extra = "always @* begin sub_0 = %s; for (k = 0; k < 3; k = k + 1) if (a[k]) sub_0 = {sub_0[%d:0], sub_0[%d]} ^ %s; end" % (expr(1), W - 2, W - 1, r.choice(["b", "X", "k"]))
    cell = """module leaf #(parameter Z = 0) (input clk, input [%(M)d:0] p, output [%(M)d:0] o);
  reg [%(M)d:0] h; assign o = h ^ (p >> 1) ^ Z;
  always @(posedge clk) %(leaf)s
endmodule
module cell1 #(parameter X = 0, Y = 0, SEED = 5) (input clk, clk2, rst, input [%(M)d:0] d, n, e, s, w, thru, output reg [%(M)d:0] a, output [%(M)d:0] q, pass);
  reg [%(M)d:0] b, c, m[0:7], sub_0; wire [%(M)d:0] sub_1; integer i, k;
  %(start)s
  %(extra)s
  leaf #(SEED) l(clk, %(sub)s, sub_1);
  assign q = %(q)s;
  assign pass = %(pass)s;
  always @(posedge clk) begin %(rst)sbegin %(first)s end end
  always @(posedge %(clk2)s) begin %(rst_c)sbegin %(second)s end end
endmodule
""" % dict(M=W - 1, start=start, extra=extra, sub=r.choice(["a", "b ^ c", "d"]), q=expr(2), rst=rst, rst_c=rst_c, clk2=clk2,
           first="\n    ".join(first), second="\n    ".join(second),
           leaf=r.choice(["h <= p;", "if (p[0]) h <= h + p; else h <= p;", "h <= {h[%d:0], ^p};" % (W - 2)]),
           **{"pass": expr(1, True)})
    odd = r.random() < 0.5
    conn = lambda x, y, out: out % ((y % ny) * nx + x % nx)
    wires = []
    for y in range(ny):
        for x in range(nx):
            i = y * nx + x
            side = lambda dx, dy: ("a[%d]" if r0 else "q[%d]") % (((y + dy) % ny) * nx + (x + dx) % nx) if torus or (0 <= x + dx < nx and 0 <= y + dy < ny) else edge
            r0, edge = True, "d ^ 1" if seed % 3 == 0 else "0"
            thru = "pass[%d]" % (i - 1) if x else "d"
            seedof = r.choice([5, 5, 5, 9]) if odd else 5
            wires.append("  cell1 #(%d, %d, %d) u%d(clk, clk2, rst, %s, %s, %s, %s, %s, %s, a[%d], q[%d], pass[%d]);"
                         % (x, y, seedof, i, "d" if seed % 2 else "d + %d" % x, side(0, -1), side(1, 0), side(0, 1), side(-1, 0), thru, i, i, i))
    total = nx * ny
    look = r.choice(["every", "every", "some", "end"])
    show = '$display("%0d %h %h %h", t, a[t % ' + str(total) + '], q[(t * 7) % ' + str(total) + '], pass[' + str(total - 1) + ']);'
    cycles = r.choice([40, 90, 200])
    return cell + """module top;
  reg clk = 0, clk2 = 0, rst = 1; reg [%d:0] d = 1; integer t, j, seed = %d;
  wire [%d:0] a[0:%d], q[0:%d], pass[0:%d];
%s
  initial begin
    for (t = 0; t < %d; t = t + 1) begin
      #1 clk = 1; %s #1 clk = 0; %s
      rst = t < 3 || t == %d;
      %s
      if (t == %d) d = 'bx; if (t == %d) d = %d;
      %s
    end
    for (j = 0; j < %d; j = j + 1) begin t = j; #1 %s end
    $finish;
  end
endmodule
""" % (W - 1, seed, W - 1, total - 1, total - 1, total - 1, "\n".join(wires), cycles,
       "if (t % 3 == 0) clk2 = 1;" if clocks == 2 else "", "clk2 = 0;" if clocks == 2 else "", r.choice([1000, cycles // 2]),
       r.choice(["d = {$random(seed), $random(seed)};", "if (t % 8 == 0) d = $random(seed);", "d = d + 3;", ""]),
       r.choice([1000, cycles // 3]), cycles // 3 + r.randint(1, 9), r.randrange(8),
       {"every": show, "some": "if (t % 11 == 0) " + show, "end": ""}[look], total, show)


if __name__ == "__main__":
    sys.stdout.write(source(int(sys.argv[1])))
