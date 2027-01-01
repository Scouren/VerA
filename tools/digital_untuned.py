#!/usr/bin/env python3
"""Designs that nobody has tuned the compiler for, as Verilog: what tools/digital_race.py compares with Verilator beside rv32,
crypto and mix. Each is written as such a circuit is usually written, with the constructs that come with it.

    tools/digital_rtl.py KIND[:SIZE...]:CYCLES      (this file is its library)

    ooo:N[:W]    an out-of-order core: rename table, reorder buffer, wake-up and select, arrays of single bits
    noc:K        a K x K mesh of routers with 5 ports, queues of 4 flits, round robin arbiters
    xbar:N:W     an N x N crossbar of W bits
    fir:T[:CH]   CH transposed filters of T signed taps, a complex rotation, saturation
    mem:A[:B]    B memories of 2^A words with bypass
    tri:N        N tri-state drivers on a bus, and a bus of bufif1
    latch:N      two-phase latches, clock gates made of latches, a clock divided by 3
    idle:N       N different blocks that work in one cycle of 20
    busy:N       N 64-bit registers that all change in every cycle
    chain:N      a path through N small modules
    wide:W       arithmetic on W bits, indexed writes
    rom:N        `case` ROMs of N words, a sparse one, `casez` decoders
    wallace:W    a multiplier of full adder modules
    func:N       functions and tasks with loops: gcd, sort, leading zeros
    xr:N         most state is x for ever
    chk:N[:P]    fifos with checks as they are written in RTL: $display and $finish under conditions that do not come true, a message every
                 P cycles (0: never), a module that nobody uses, a tied-off input
    cells:N      a mapped netlist of N bits, an instance a line: a carry chain, a multiplexer, flip-flops, an LFSR out of library
                 cells with module paths and timing checks

All are free of races.
"""
import random

HEAD = "module bench(input clk, input rst, input [31:0] sel, output [31:0] q);\n"
LF = "{%s[62:0], %s[63]^%s[62]^%s[60]^%s[59]}"
def lfsr(n): return LF % ((n,) * 5)
def rnd64(name="s", seed="64'h0123456789abcdef"):
    # xorshift64: every bit is fresh in every cycle
    return f"""  reg [63:0] {name}; wire [63:0] {name}_1 = {name} ^ ({name} << 13), {name}_2 = {name}_1 ^ ({name}_1 >> 7), {name}_n = {name}_2 ^ ({name}_2 << 17);
  always @(posedge clk) if (rst) {name} <= {seed}; else {name} <= {name}_n;
"""

def clog(n):
    return max(1, (n - 1).bit_length())

def ooo(n, w=2):
    """Rename table, reorder buffer, issue queue with wake-up by tag compare, oldest-first select, w wide."""
    t = clog(n)
    return HEAD + rnd64() + f"""
  localparam N={n}, W={w}, T={t};
  reg [T-1:0] head, tail; reg [T:0] count;
  reg [31:0] val [0:N-1]; reg done [0:N-1]; reg busy [0:N-1]; reg issued [0:N-1];
  reg [2:0] op [0:N-1]; reg [4:0] rd [0:N-1]; reg [T-1:0] ta [0:N-1], tb [0:N-1]; reg ra [0:N-1], rb [0:N-1];
  reg [31:0] va [0:N-1], vb [0:N-1];
  reg [31:0] arf [0:31]; reg map_v [0:31]; reg [T-1:0] map_t [0:31];
  reg ex_v [0:W-1]; reg [T-1:0] ex_t [0:W-1]; reg [31:0] ex_r [0:W-1];
  reg wb_v [0:W-1]; reg [T-1:0] wb_t [0:W-1]; reg [31:0] wb_r [0:W-1];
  reg pick_v [0:W-1]; reg [T-1:0] pick_t [0:W-1]; reg [N-1:0] taken; reg [T-1:0] at; reg [31:0] committed, stalls, sum;
  integer i, j, k; reg [4:0] a, b, d; reg [T-1:0] tg; reg [15:0] ins; reg [T:0] c2; reg go;
  function [31:0] alu(input [2:0] o, input [31:0] x, input [31:0] y);
    case (o) 0: alu = x + y; 1: alu = x - y; 2: alu = x ^ y; 3: alu = x & y; 4: alu = x | y; 5: alu = x << y[4:0]; 6: alu = x >> y[4:0]; default: alu = {{31'd0, x < y}}; endcase
  endfunction
  always @* begin
    taken = 0;
    for (j = 0; j < W; j = j + 1) begin
      pick_v[j] = 0; pick_t[j] = 0;
      for (i = N-1; i >= 0; i = i - 1) begin
        at = head + i;
        if (busy[at] && !issued[at] && ra[at] && rb[at] && !taken[at]) begin pick_v[j] = 1; pick_t[j] = at; end
      end
      if (pick_v[j]) taken[pick_t[j]] = 1;
    end
  end
  always @(posedge clk) if (rst) begin
    head <= 0; tail <= 0; count <= 0; committed <= 0; stalls <= 0; sum <= 0;
    for (i = 0; i < N; i = i + 1) begin busy[i] <= 0; done[i] <= 0; issued[i] <= 0; val[i] <= 0; op[i] <= 0; rd[i] <= 0; ta[i] <= 0; tb[i] <= 0; ra[i] <= 0; rb[i] <= 0; va[i] <= 0; vb[i] <= 0; end
    for (i = 0; i < 32; i = i + 1) begin arf[i] <= i * 32'h01010101; map_v[i] <= 0; map_t[i] <= 0; end
    for (i = 0; i < W; i = i + 1) begin ex_v[i] <= 0; ex_t[i] <= 0; ex_r[i] <= 0; wb_v[i] <= 0; wb_t[i] <= 0; wb_r[i] <= 0; end
  end else begin : run
    c2 = count;
    // write back and wake up
    for (j = 0; j < W; j = j + 1) begin
      wb_v[j] <= ex_v[j]; wb_t[j] <= ex_t[j]; wb_r[j] <= ex_r[j];
      if (wb_v[j]) begin
        val[wb_t[j]] <= wb_r[j]; done[wb_t[j]] <= 1;
        for (i = 0; i < N; i = i + 1) if (busy[i] && !issued[i]) begin
          if (!ra[i] && ta[i] == wb_t[j]) begin ra[i] <= 1; va[i] <= wb_r[j]; end
          if (!rb[i] && tb[i] == wb_t[j]) begin rb[i] <= 1; vb[i] <= wb_r[j]; end
        end
      end
      ex_v[j] <= pick_v[j]; ex_t[j] <= pick_t[j];
      if (pick_v[j]) begin ex_r[j] <= alu(op[pick_t[j]], va[pick_t[j]], vb[pick_t[j]]); issued[pick_t[j]] <= 1; end
    end
    // commit, in order
    go = 1;
    for (j = 0; j < W; j = j + 1) begin
      tg = head + j;
      if (go && busy[tg] && done[tg]) begin
        arf[rd[tg]] <= val[tg]; busy[tg] <= 0; done[tg] <= 0; issued[tg] <= 0; c2 = c2 - 1;
        if (map_v[rd[tg]] && map_t[rd[tg]] == tg) map_v[rd[tg]] <= 0;
        head <= tg + 1; committed <= committed + j + 1; sum <= {{sum[30:0], sum[31]}} ^ val[tg];
      end else go = 0;
    end
    // rename and dispatch one instruction a cycle; a source that is being written back waits (no bypass)
    ins = s[40:25]; a = ins[4:0]; b = ins[9:5]; d = ins[14:10];
    go = count < N - 1;
    for (j = 0; j < W; j = j + 1) if (wb_v[j] && ((map_v[a] && map_t[a] == wb_t[j]) || (map_v[b] && map_t[b] == wb_t[j]))) go = 0;
    for (j = 0; j < W; j = j + 1) begin tg = head + j; if (busy[tg] && done[tg] && (rd[tg] == a || rd[tg] == b || rd[tg] == d)) go = 0; end
    if (go) begin
      busy[tail] <= 1; done[tail] <= 0; issued[tail] <= 0; op[tail] <= s[20:18]; rd[tail] <= d;
      ta[tail] <= map_t[a]; tb[tail] <= map_t[b];
      ra[tail] <= !map_v[a] || done[map_t[a]]; va[tail] <= map_v[a] ? val[map_t[a]] : arf[a];
      rb[tail] <= !map_v[b] || done[map_t[b]]; vb[tail] <= map_v[b] ? val[map_t[b]] : arf[b];
      map_v[d] <= 1; map_t[d] <= tail; tail <= tail + 1; c2 = c2 + 1;
    end else stalls <= stalls + 1;
    count <= c2;
  end
  assign q = sel[5] ? (sel[0] ? committed ^ sum : stalls) : arf[sel[4:0]];
endmodule
""", 34

def noc(k, fl=64):
    """k x k mesh of routers: 5 ports, input queues of 4 flits, XY routing, round robin."""
    b = clog(k)
    return f"""
module fifo4 #(parameter W=8) (input clk, input rst, input push, input [W-1:0] d, input pop, output [W-1:0] o, output empty, output full);
  reg [W-1:0] m [0:3]; reg [1:0] r, w; reg [2:0] n;
  assign o = m[r]; assign empty = n == 0; assign full = n >= 3;
  always @(posedge clk) if (rst) begin r <= 0; w <= 0; n <= 0; m[0] <= 0; m[1] <= 0; m[2] <= 0; m[3] <= 0; end
    else begin if (push) begin m[w] <= d; w <= w + 1; end if (pop) r <= r + 1; n <= n + push - pop; end
endmodule
module arb5(input clk, input rst, input [4:0] req, input en, output reg [4:0] gnt);
  reg [2:0] last; integer i; reg [2:0] j; reg f;
  always @* begin gnt = 0; f = 0; j = last;
    for (i = 0; i < 5; i = i + 1) begin j = j == 4 ? 0 : j + 1; if (!f && req[j]) begin gnt[j] = 1; f = 1; end end end
  always @(posedge clk) if (rst) last <= 0; else if (en) case (gnt) 5'd1: last <= 0; 5'd2: last <= 1; 5'd4: last <= 2; 5'd8: last <= 3; 5'd16: last <= 4; default: ; endcase
endmodule
module router #(parameter X=0, Y=0, F={fl}, B={b}) (input clk, input rst, input [4:0] iv, input [5*F-1:0] id, output [4:0] ifull, output [4:0] ov, output [5*F-1:0] od, input [4:0] ofull);
  wire [F-1:0] h [0:4]; wire [4:0] empty; wire [4:0] want [0:4]; wire [4:0] g [0:4]; wire [4:0] pop;
  genvar p, o;
  generate for (p = 0; p < 5; p = p + 1) begin : inp
    fifo4 #(F) f(clk, rst, iv[p], id[p*F +: F], pop[p], h[p], empty[p], ifull[p]);
    wire [B-1:0] dx = h[p][B-1:0], dy = h[p][8+B-1:8];
    assign want[p] = empty[p] ? 5'd0 : dx > X ? 5'd2 : dx < X ? 5'd8 : dy > Y ? 5'd4 : dy < Y ? 5'd1 : 5'd16;
    assign pop[p] = g[0][p] | g[1][p] | g[2][p] | g[3][p] | g[4][p];
  end
  for (o = 0; o < 5; o = o + 1) begin : outp
    wire [4:0] req = ofull[o] ? 5'd0 : {{want[4][o], want[3][o], want[2][o], want[1][o], want[0][o]}};
    arb5 a(clk, rst, req, |req, g[o]);
    assign ov[o] = |g[o];
    assign od[o*F +: F] = ({{F{{g[o][0]}}}} & h[0]) | ({{F{{g[o][1]}}}} & h[1]) | ({{F{{g[o][2]}}}} & h[2]) | ({{F{{g[o][3]}}}} & h[3]) | ({{F{{g[o][4]}}}} & h[4]);
  end endgenerate
endmodule
module node #(parameter X=0, Y=0, F={fl}, B={b}, K={k}) (input clk, input rst, output iv, output [F-1:0] id, input full, input ov, input [F-1:0] od, output reg [31:0] sum);
  reg [31:0] r; wire [31:0] r1 = r ^ (r << 13), r2 = r1 ^ (r1 >> 17), rn = r2 ^ (r2 << 5);
  assign iv = !full && r[31:29] == 0 && !rst;
  assign id = {{r, r[23:16] ^ 8'(X), 5'd0, 3'(r[10:8] % K), 5'd0, 3'(r[14:12] % K)}};
  always @(posedge clk) if (rst) begin r <= 32'h1234567 + X * 77 + Y * 1231; sum <= 0; end else begin r <= rn; if (ov) sum <= {{sum[30:0], sum[31]}} ^ od[F-1:F-32]; end
endmodule
""".replace("8'(X)", "XX").replace("3'(r[10:8] % K)", "ty").replace("3'(r[14:12] % K)", "tx").replace("  assign iv = !full", "  wire [7:0] XX = X; wire [2:0] tx = r[14:12] % K, ty = r[10:8] % K;\n  assign iv = !full") + HEAD + f"""
  localparam K={k}, F={fl};
  wire [4:0] iv [0:K*K-1], ifull [0:K*K-1], ov [0:K*K-1], ofull [0:K*K-1]; wire [5*F-1:0] id [0:K*K-1], od [0:K*K-1]; wire [31:0] sum [0:K*K-1];
  genvar x, y;
  generate for (y = 0; y < K; y = y + 1) begin : gy for (x = 0; x < K; x = x + 1) begin : gx
    wire niv; wire [F-1:0] nid;
    router #(x, y) r(clk, rst, iv[y*K+x], id[y*K+x], ifull[y*K+x], ov[y*K+x], od[y*K+x], ofull[y*K+x]);
    node #(x, y) n(clk, rst, niv, nid, ifull[y*K+x][4], ov[y*K+x][4], od[y*K+x][4*F +: F], sum[y*K+x]);
    assign iv[y*K+x][4] = niv, id[y*K+x][4*F +: F] = nid, ofull[y*K+x][4] = 1'b0;
    if (y > 0)   begin assign iv[y*K+x][0] = ov[(y-1)*K+x][2], id[y*K+x][0 +: F] = od[(y-1)*K+x][2*F +: F], ofull[y*K+x][0] = ifull[(y-1)*K+x][2]; end else begin assign iv[y*K+x][0] = 0, id[y*K+x][0 +: F] = 0, ofull[y*K+x][0] = 1; end
    if (x < K-1) begin assign iv[y*K+x][1] = ov[y*K+x+1][3], id[y*K+x][F +: F] = od[y*K+x+1][3*F +: F], ofull[y*K+x][1] = ifull[y*K+x+1][3]; end else begin assign iv[y*K+x][1] = 0, id[y*K+x][F +: F] = 0, ofull[y*K+x][1] = 1; end
    if (y < K-1) begin assign iv[y*K+x][2] = ov[(y+1)*K+x][0], id[y*K+x][2*F +: F] = od[(y+1)*K+x][0 +: F], ofull[y*K+x][2] = ifull[(y+1)*K+x][0]; end else begin assign iv[y*K+x][2] = 0, id[y*K+x][2*F +: F] = 0, ofull[y*K+x][2] = 1; end
    if (x > 0)   begin assign iv[y*K+x][3] = ov[y*K+x-1][1], id[y*K+x][3*F +: F] = od[y*K+x-1][F +: F], ofull[y*K+x][3] = ifull[y*K+x-1][1]; end else begin assign iv[y*K+x][3] = 0, id[y*K+x][3*F +: F] = 0, ofull[y*K+x][3] = 1; end
  end end endgenerate
  assign q = sum[sel[15:0] % (K*K)];
endmodule
""", k * k

def fir(t, ch=2):
    """ch channels of a transposed FIR with t signed taps, a complex rotation, rounding and saturation."""
    r = random.Random(7)
    co = [r.randrange(-131072, 131072) for _ in range(t * ch)]
    sg = lambda v, w: f"-{w}'sd{-v}" if v < 0 else f"{w}'sd{v}"
    out = """
module tap #(parameter signed [17:0] C=1) (input clk, input rst, input signed [15:0] x, input signed [47:0] ci, output reg signed [47:0] co);
  reg signed [15:0] x1; reg signed [33:0] p;
  always @(posedge clk) if (rst) begin x1 <= 0; p <= 0; co <= 0; end else begin x1 <= x; p <= x1 * C; co <= ci + p; end
endmodule
module sat(input signed [47:0] a, output signed [15:0] y);
  wire signed [47:0] r = (a + 48'sd32768) >>> 16;
  assign y = r > 48'sd32767 ? 16'sd32767 : r < -48'sd32768 ? -16'sd32768 : r[15:0];
endmodule
""" + HEAD + rnd64()
    for c in range(ch):
        out += f"  wire signed [15:0] x{c} = s[{16*(c%4)+15}:{16*(c%4)}]; wire signed [47:0] c{c}_0 = 48'sd0;\n"
        for i in range(t):
            out += f"  wire signed [47:0] c{c}_{i+1}; tap #({sg(co[c*t+i],18)}) t{c}_{i}(clk, rst, x{c}, c{c}_{i}, c{c}_{i+1});\n"
        out += f"  wire signed [15:0] y{c}; sat s{c}(c{c}_{t}, y{c});\n"
    out += "  reg signed [31:0] re, im; reg [31:0] acc; reg signed [15:0] wr, wi;\n  always @(posedge clk) if (rst) begin re <= 0; im <= 0; acc <= 0; wr <= 16'sd30000; wi <= 16'sd12000; end else begin\n"
    out += "    re <= y0 * wr - y1 * wi; im <= y0 * wi + y1 * wr; wr <= wr - (wi >>> 4); wi <= wi + (wr >>> 4); acc <= {acc[30:0], acc[31]} ^ re ^ (im >>> 3)" + "".join(f" ^ y{c}" for c in range(2, ch)) + "; end\n"
    return out + "  assign q = sel[0] ? acc : re ^ im;\nendmodule\n", 2

def mem(a, banks=2):
    """Deep memories: a write and two reads a cycle at random places, with bypass and byte enables."""
    o = f"""
module bank #(parameter A={a}, S=1) (input clk, input rst, input [63:0] s, output reg [31:0] acc);
  reg [31:0] m [0:(1<<A)-1]; reg [31:0] r0, r1, wd1; reg [A-1:0] wa1, a0q; reg we1; integer i;
  initial for (i = 0; i < (1<<A); i = i + 1) m[i] = i * 32'h9e3779b9 + S;
  wire [A-1:0] ra0 = s[A-1:0] ^ S, ra1 = s[A+20:21] + S, wa = s[A+43-(A>20?A-20:0):44-(A>20?A-20:0)]; wire we = s[3] | s[9]; wire [31:0] wd = s[47:16] + acc;
  always @(posedge clk) if (rst) begin r0 <= 0; r1 <= 0; acc <= 0; wa1 <= 0; we1 <= 0; wd1 <= 0; a0q <= 0; end else begin
    if (we) m[wa] <= wd;
    r0 <= we && wa == ra0 ? wd : m[ra0]; r1 <= we1 && wa1 == ra1 ? wd1 : m[ra1];
    we1 <= we; wa1 <= wa; wd1 <= wd; a0q <= ra0;
    acc <= {{acc[30:0], acc[31]}} ^ (r0 + r1) ^ a0q;
  end
endmodule
""" + HEAD + rnd64() + f"  wire [31:0] a [0:{banks-1}];\n  genvar i; generate for (i = 0; i < {banks}; i = i + 1) begin : b bank #(.S(i*3+1)) u(clk, rst, {{s[31:0], s[63:32]}} ^ (s << i), a[i]); end endgenerate\n"
    return o + f"  assign q = a[sel % {banks}];\nendmodule\n", banks

def xbar(n, w):
    """n x n crossbar of w bits: requests, a round robin arbiter for each output, registered."""
    b = clog(n)
    return f"""
module out #(parameter N={n}, W={w}, B={b}, ME=0) (input clk, input rst, input [N*B-1:0] dst, input [N-1:0] v, input [N*W-1:0] d, output reg [W-1:0] o, output reg ov, output [N-1:0] g);
  reg [N-1:0] req, mask; reg [B-1:0] w1; reg f; integer i;
  always @* begin for (i = 0; i < N; i = i + 1) req[i] = v[i] && dst[i*B +: B] == ME; end
  always @* begin f = 0; w1 = 0;
    for (i = N-1; i >= 0; i = i - 1) if (req[i]) begin w1 = i; f = 1; end
    for (i = N-1; i >= 0; i = i - 1) if (req[i] && mask[i]) w1 = i; end
  assign g = f ? {{{{(N-1){{1'b0}}}}, 1'b1}} << w1 : {{N{{1'b0}}}};
  always @(posedge clk) if (rst) begin mask <= 0; o <= 0; ov <= 0; end else begin ov <= f; if (f) begin o <= d[w1*W +: W]; mask <= ~(({{N{{1'b1}}}}) >> (N-1-w1)); end end
endmodule
module src #(parameter W={w}, B={b}, ME=0) (input clk, input rst, input go, output reg [W-1:0] d, output v, output [B-1:0] dst);
  reg [31:0] r; wire [31:0] r1 = r ^ (r << 13), r2 = r1 ^ (r1 >> 17), rn = r2 ^ (r2 << 5);
  assign v = r[7:6] != 0; assign dst = r[8 +: B];
  always @(posedge clk) if (rst) begin r <= 32'h2545f491 * (ME + 1); d <= ME; end else if (go || !v) begin r <= rn; d <= {{d[W-33:0], rn}}; end
endmodule
""" + HEAD + f"""
  localparam N={n}, W={w}, B={b};
  wire [N*B-1:0] dst; wire [N-1:0] v; wire [N*W-1:0] d; wire [N*W-1:0] o; wire [N-1:0] ov; wire [N-1:0] g [0:N-1]; reg [N-1:0] go; reg [31:0] acc [0:N-1]; integer k;
  genvar i;
  generate for (i = 0; i < N; i = i + 1) begin : p
    src #(.ME(i)) s(clk, rst, go[i], d[i*W +: W], v[i], dst[i*B +: B]);
    out #(.ME(i)) x(clk, rst, dst, v, d, o[i*W +: W], ov[i], g[i]);
    always @(posedge clk) if (rst) acc[i] <= 0; else if (ov[i]) acc[i] <= {{acc[i][30:0], acc[i][31]}} ^ o[i*W +: 32] ^ o[i*W+W-32 +: 32];
  end endgenerate
  always @* begin go = 0; for (k = 0; k < N; k = k + 1) go = go | g[k]; end
  assign q = acc[sel % N];
endmodule
""", n

def tri(n, w=32):
    """n tri-state drivers on a bus, one enabled at a time, and a second bus of bufif1."""
    b = clog(n)
    return f"""
module drv #(parameter W={w}, ME=0) (input clk, input rst, input [15:0] at, inout [W-1:0] bus, inout [7:0] by, output reg [31:0] acc);
  reg [W-1:0] r; wire en = at == ME;
  assign bus = en ? r : {{W{{1'bz}}}};
  bufif1 g[7:0](by, r[7:0], en);
  always @(posedge clk) if (rst) begin r <= ME * 32'h01000193; acc <= 0; end else if (!en) begin r <= {{r[W-2:0], r[W-1]}} + bus; acc <= acc ^ bus ^ by; end
endmodule
""" + HEAD + rnd64() + f"""
  wire [{w-1}:0] bus; wire [7:0] by; wire [31:0] a [0:{n-1}]; reg [15:0] at;
  always @(posedge clk) if (rst) at <= 0; else at <= s[20:5] % {n};
  genvar i; generate for (i = 0; i < {n}; i = i + 1) begin : d drv #(.ME(i)) u(clk, rst, at, bus, by, a[i]); end endgenerate
  assign q = a[sel % {n}];
endmodule
""", n

def latch(n):
    """n stages of two-phase latches, a latch-based clock gate per stage, a clock divided by 3."""
    return f"""
module stage #(parameter ME=0) (input clk, input rst, input [31:0] d, input en, output [31:0] o, output reg [31:0] cnt);
  reg [31:0] m, l; reg ge; wire gclk = clk & ge;
  always @* if (!clk) m = rst ? ME : d + (l ^ ME);
  always @* if (clk) l = m;
  always @* if (!clk) ge = en | rst;
  always @(posedge gclk) if (rst) cnt <= 0; else cnt <= {{cnt[30:0], cnt[31]}} + m;
  assign o = l;
endmodule
""" + HEAD + rnd64() + f"""
  reg [1:0] dv; reg c3; always @(negedge clk) if (rst) begin dv <= 0; c3 <= 0; end else begin dv <= dv == 2 ? 0 : dv + 1; c3 <= dv == 0; end
  reg [31:0] slow; reg hold; always @(posedge clk) hold <= rst; always @(posedge c3) if (hold) slow <= 1; else slow <= {{slow[30:0], slow[31]^slow[21]^slow[1]^slow[0]}};
  initial slow = 32'd1;
  wire [31:0] w [0:{n}]; wire [31:0] c [0:{n-1}]; assign w[0] = s[31:0];
  genvar i; generate for (i = 0; i < {n}; i = i + 1) begin : g stage #(.ME(i*77+1)) u(clk, rst, w[i], s[(i*7)%64] & slow[i%32], w[i+1], c[i]); end endgenerate
  assign q = sel[31] ? slow ^ w[{n}] : c[sel[15:0] % {n}];
endmodule
""", n

def idle(n, every=20, D=None):
    """n different blocks; each does something in one cycle of `every`."""
    r = random.Random(99); mods = []; o = HEAD + rnd64() + f"  reg [7:0] t; always @(posedge clk) if (rst) t <= 0; else t <= t == {every-1} ? 0 : t + 1;\n  wire go = t == 0;\n"
    st = []
    for i in range(n):
        b = D.Block(f"block{i}", r, 64, 32); r.choice([D.pipeline, D.machine, D.memory, D.network, D.lfsr])(b)
        # one enable for the whole block: every register of the block keeps its value in the other cycles
        t = b.wrap().replace("input in_valid,", "input ce, input in_valid,").replace("  end else begin", "  end else if (ce) begin").replace("  else begin", "  else if (ce) begin")
        mods.append(t)
        src = "s" if i % 8 == 0 else f"{{d{i-1}, d{i-1} ^ s[31:0]}}"
        o += f"  wire v{i}; wire [31:0] d{i}, st{i}; block{i} b{i}(.clk(clk), .rst(rst), .ce(go), .in_valid(s[{(i*5)%64}] | s[{(i*11+3)%64}]), .in_data({src}), .out_valid(v{i}), .out_data(d{i}), .status(st{i}));\n"
        st.append(f"st{i}")
    o += f"  wire [31:0] a [0:{n-1}];\n" + "".join(f"  assign a[{i}] = {x};\n" for i, x in enumerate(st)) + f"  assign q = a[sel % {n}];\nendmodule\n"
    return "\n".join(mods) + o, n

def busy(n):
    """n 64-bit registers that all change in every cycle, each from three others: no enable anywhere."""
    r = random.Random(5); o = HEAD; seq = []; rs = []
    for i in range(n):
        o += f"  reg [63:0] r{i};\n"; rs.append(f"r{i} <= 64'h{r.getrandbits(64):x};")
        a, b, c = (r.randrange(n) for _ in range(3)); k = r.randrange(1, 63); f = r.randrange(6)
        e = [f"(r{a} + r{b}) ^ {{r{c}[{k-1}:0], r{c}[63:{k}]}}", f"~(r{a} & r{b}) ^ r{c}", f"r{a} - (r{b} >> {k})", f"(r{a} | r{b}) + {{r{c}[31:0], r{c}[63:32]}}", f"r{a}[{k}] ? r{b} + 64'h{r.getrandbits(64):x} : ~r{c}", f"{{r{a}[31:0] * r{b}[47:16], r{c}[31:0] ^ r{b}[63:32]}}"][f]
        seq.append(f"r{i} <= ({e}) + 64'h{r.getrandbits(64)|1:x};")
    o += "  always @(posedge clk) if (rst) begin " + "\n    ".join(rs) + " end else begin\n    " + "\n    ".join(seq) + " end\n"
    o += f"  wire [63:0] a [0:{n-1}];\n" + "".join(f"  assign a[{i}] = r{i};\n" for i in range(n))
    return o + f"  wire [63:0] p = a[sel % {n}]; assign q = p[63:32] ^ p[31:0];\nendmodule\n", n

def chain(n):
    """A combinational path through n small modules, each different, between two registers."""
    r = random.Random(3); o = "\n"
    for k in range(8):
        e = [f"a + 32'h{r.getrandbits(32):x}", "a ^ {a[18:0], a[31:19]} ^ b", "s ? a - b : a + b", "{a[7:0], a[31:8]} + b", "(a << 3) ^ (a >> 5) ^ b", "a[4] ? ~a : a ^ b", "a & {b[15:0], b[31:16]} | (b & ~a)", "a < b ? b - a : a - b"][k]
        o += f"module l{k}(input [31:0] a, input [31:0] b, input s, output [31:0] y); assign y = {e}; endmodule\n"
    o += HEAD + rnd64() + "  reg [31:0] a0, b, acc; wire [31:0] w0 = a0;\n"
    for i in range(n):
        o += f"  wire [31:0] w{i+1}; l{r.randrange(8)} u{i}(w{i}, {'b' if i < 3 or r.random()<.5 else 'w%d' % (i - r.randrange(1, 4))}, s[{i%64}], w{i+1});\n"
    return o + f"  always @(posedge clk) if (rst) begin a0 <= 1; b <= 2; acc <= 0; end else begin a0 <= s[31:0]; b <= s[63:32]; acc <= {{acc[30:0], acc[31]}} ^ w{n}; end\n  assign q = acc;\nendmodule\n", 1

def wide(w, st=4):
    """st stages of w-bit arithmetic: add, variable shift, compare, reduce, rotate, indexed write."""
    o = HEAD + rnd64() + f"  reg [{w-1}:0] x0; reg [31:0] acc; reg c;\n  always @(posedge clk) if (rst) x0 <= 1; else begin x0 <= {{x0[{w-65}:0], x0[{w-1}:{w-64}] ^ s}}; end\n"
    for i in range(1, st + 1):
        p = f"x{i-1}"
        o += f"""  reg [{w-1}:0] x{i}, y{i}; reg g{i};
  always @(posedge clk) if (rst) begin x{i} <= {i}; y{i} <= 0; g{i} <= 0; end else begin
    y{i} <= ({p} + {{y{i}[{w-2}:0], y{i}[{w-1}]}}) ^ ({p} >> s[{i+8}:{i}]);
    x{i} <= g{i} ? y{i} & ~({p} << s[{i+20}:{i+12}]) : y{i} | {p};
    x{i}[s[{i+30}:{i+26}] * 8 +: 8] <= s[{i+40}:{i+33}];
    g{i} <= (y{i} > {p}) ^ (^x{i}) ^ (y{i}[{w//2}:3] == {p}[{w//2}:3]);
  end
"""
    return o + f"  always @(posedge clk) if (rst) acc <= 0; else acc <= {{acc[30:0], acc[31]}} ^ x{st}[31:0] ^ x{st}[{w-1}:{w-32}] ^ {{31'd0, g{st}}};\n  assign q = sel == 0 ? acc : x{st}[(sel % {w//32}) * 32 +: 32];\nendmodule\n", w // 32

def rom(n, k=4):
    """k microcoded machines with case ROMs: n words of 48 bits (dense), a sparse one, a casez decoder."""
    r = random.Random(11); b = clog(n); o = ""
    for m in range(k):
        o += f"module rom{m}(input [{b-1}:0] a, output reg [47:0] d);\n  always @* case (a)\n" + "".join(f"    {b}'d{i}: d = 48'h{r.getrandbits(48):012x};\n" for i in range(n) if r.random() < .97) + "    default: d = 48'h123456789abc;\n  endcase\nendmodule\n"
        o += f"module sparse{m}(input [15:0] a, output reg [15:0] d);\n  always @* case (a)\n" + "".join(f"    16'h{x:04x}: d = 16'h{r.getrandbits(16):04x};\n" for x in sorted(r.sample(range(4096), min(n // 4, 1024)))) + "    default: d = a ^ 16'h5a5a;\n  endcase\nendmodule\n"
        o += f"module dec{m}(input [11:0] a, output reg [7:0] d);\n  always @* casez (a)\n"
        for i in range(24):
            z = "".join(r.choice("01??") for _ in range(12)); o += f"    12'b{z}: d = 8'd{r.randrange(256)};\n"
        o += "    default: d = a[7:0];\n  endcase\nendmodule\n"
    o += HEAD + rnd64() + f"  wire [31:0] a [0:{k-1}];\n"
    for m in range(k):
        o += f"""  reg [{b-1}:0] pc{m}; reg [31:0] r{m}; wire [47:0] i{m}; wire [15:0] sp{m}; wire [7:0] de{m};
  rom{m} rm{m}(pc{m}, i{m}); sparse{m} s{m}({{4'd0, r{m}[11:0]}}, sp{m}); dec{m} d{m}(i{m}[11:0] ^ r{m}[23:12], de{m});
  always @(posedge clk) if (rst) begin pc{m} <= 0; r{m} <= {m}; end else begin pc{m} <= i{m}[47] ^ s[{m}] ? i{m}[{b+11}:12] : pc{m} + 1; r{m} <= {{r{m}[26:0], r{m}[31:27]}} + {{sp{m}, de{m}, i{m}[31:24]}}; end
  assign a[{m}] = r{m};
"""
    return o + f"  assign q = a[sel % {k}];\nendmodule\n", k

def wallace(w):
    """A w x w array multiplier of full adder modules (generate), registered at both ends."""
    return f"""
module ha(input a, input b, output s, output c); xor(s, a, b); and(c, a, b); endmodule
module fa(input a, input b, input ci, output s, output c); wire x = a ^ b; assign s = x ^ ci; assign c = (a & b) | (x & ci); endmodule
""" + HEAD + rnd64() + f"""
  localparam W={w};
  reg [W-1:0] a, b; reg [2*W-1:0] p; reg [31:0] acc;
  wire [W-1:0] sm [0:W], cy [0:W]; wire [2*W-1:0] pr; genvar i, j;
  assign sm[0] = {{W{{1'b0}}}}, cy[0] = {{W{{1'b0}}}};
  generate for (i = 0; i < W; i = i + 1) begin : r
    for (j = 0; j < W; j = j + 1) begin : c
      wire up; if (j == W-1) assign up = 1'b0; else assign up = sm[i][j+1];
      fa f(a[j] & b[i], up, cy[i][j], sm[i+1][j], cy[i+1][j]);
    end
    assign pr[i] = sm[i+1][0];
  end
  wire [W:0] rc; assign rc[0] = 1'b0;
  for (j = 0; j < W; j = j + 1) begin : l
    wire up; if (j == W-1) assign up = 1'b0; else assign up = sm[W][j+1];
    fa f(up, cy[W][j], rc[j], pr[W+j], rc[j+1]);
  end endgenerate
  always @(posedge clk) if (rst) begin a <= 0; b <= 0; p <= 0; acc <= 0; end else begin a <= s[W-1:0]; b <= s[63:64-W]; p <= pr; acc <= {{acc[30:0], acc[31]}} ^ p[31:0] ^ (p >> {w}); end
  assign q = acc;
endmodule
""", 1

def func(n):
    """n units that work through functions and tasks with loops: gcd, sort, leading zeros, reverse."""
    return f"""
module unit #(parameter ME=1) (input clk, input rst, input [63:0] s, output reg [31:0] acc);
  integer i, j; reg [7:0] v [0:7]; reg [7:0] tmp; reg [63:0] srt; reg [15:0] g; reg [5:0] z; reg [31:0] rv; reg [63:0] x;
  function [15:0] gcd(input [15:0] a0, input [15:0] b0); reg [15:0] a, b, t; begin a = a0; b = b0;
    while (b != 0) begin t = a % b; a = b; b = t; end gcd = a; end endfunction
  function [5:0] clz(input [31:0] a); integer k; reg hit; begin clz = 32; hit = 0; for (k = 31; k >= 0; k = k - 1) if (!hit && a[k]) begin clz = 31 - k; hit = 1; end end endfunction
  function [31:0] rev(input [31:0] a); integer k; begin for (k = 0; k < 32; k = k + 1) rev[k] = a[31-k]; end endfunction
  task sort(input [63:0] a, output [63:0] y); begin
    for (i = 0; i < 8; i = i + 1) v[i] = a[i*8 +: 8];
    for (i = 0; i < 7; i = i + 1) for (j = 0; j < 7 - i; j = j + 1) if (v[j] > v[j+1]) begin tmp = v[j]; v[j] = v[j+1]; v[j+1] = tmp; end
    for (i = 0; i < 8; i = i + 1) y[i*8 +: 8] = v[i]; end endtask
  always @(posedge clk) if (rst) begin acc <= ME; x <= ME; end else begin
    x <= s * (2 * ME + 1) + acc;
    g = gcd(x[15:0], x[31:16]); z = clz(x[63:32] >> x[4:0]); rv = rev(x[47:16]); sort(x, srt);
    acc <= {{acc[30:0], acc[31]}} ^ srt[31:0] ^ srt[63:32] ^ rv ^ {{g, 10'd0, z}};
  end
endmodule
""" + HEAD + rnd64() + f"  wire [31:0] a [0:{n-1}]; genvar i; generate for (i = 0; i < {n}; i = i + 1) begin : u unit #(i+1) x(clk, rst, s, a[i]); end endgenerate\n  assign q = a[sel % {n}];\nendmodule\n", n

def xr(n):
    """n blocks where most state is never reset and stays x; the sum takes only what is known."""
    return f"""
module xb #(parameter ME=1) (input clk, input rst, input [63:0] s, output reg [31:0] acc);
  reg [31:0] u, v, m [0:63]; reg [31:0] k; reg [5:0] p; wire [31:0] t = u + v; wire [31:0] y = m[s[5:0]];
  always @(posedge clk) begin
    if (rst) begin acc <= ME; k <= ME; p <= 0; end else begin
      p <= p + 1; k <= {{k[30:0], k[31] ^ k[21] ^ k[1] ^ k[0]}} + s[31:0];
      if (s[9:6] == 3) m[p] <= {{t[31:16], k[15:0]}};     // the upper half of every word is x
      u <= {{u[30:0], v[3]}} ^ t; v <= t ^ k; // u and v were never given a value
      acc <= {{acc[30:0], acc[31]}} ^ k ^ {{16'd0, y[15:0] & {{16{{p > 40 && 1'b0}}}}}};
    end
  end
endmodule
""" + HEAD + rnd64() + f"  wire [31:0] a [0:{n-1}]; genvar i; generate for (i = 0; i < {n}; i = i + 1) begin : u xb #(i*5+1) x(clk, rst, s, a[i]); end endgenerate\n  assign q = a[sel % {n}];\nendmodule\n", n

def chk(n, every=0):
    """n fifos that check themselves and print; an unused module, a block that never triggers."""
    say = f"    if (seen % {every} == {every} - 1) $display(\"fifo %0d: %0d words, sum %h\", ME, seen, acc);\n" if every else ""
    return f"""
module unused(input [7:0] a, output reg [7:0] y); always @* case (a[1:0]) 0: y = a + 1; 1: y = a - 1; default: y = 0; endcase endmodule
module fifo #(parameter ME=0) (input clk, input rst, input [63:0] s, input tie, output reg [31:0] acc);
  reg [15:0] m [0:15]; reg [3:0] r, w; reg [4:0] n; reg [31:0] seen; reg [7:0] mode;
  wire push = s[ME % 60] && n < 16, pop = s[ME % 50 + 7] && n != 0; wire [15:0] o = m[r];
  always @(tie) mode = tie ? 8'd3 : 8'd5;
  always @(posedge clk) if (rst) begin r <= 0; w <= 0; n <= 0; seen <= 0; acc <= ME; end else begin
    if (push) begin m[w] <= s[31:16] + acc[15:0]; w <= w + 1; end
    if (pop) begin r <= r + 1; acc <= {{acc[30:0], acc[31]}} ^ o; seen <= seen + 1; end
    n <= n + push - pop;
    if (n > 16) begin $display("%m: overflow at %0t, %0d words", $time, n); $finish; end
    if (pop && ^o === 1'bx) begin $display("%m: unknown data at %0d", r); $stop; end
{say}  end
endmodule
""" + HEAD + rnd64() + f"  wire [31:0] a [0:{n-1}]; genvar i; generate for (i = 0; i < {n}; i = i + 1) begin : u fifo #(i) x(clk, rst, s, 1'b0, a[i]); end endgenerate\n  assign q = a[sel % {n}];\nendmodule\n", n

CELLS = """`timescale 1ns/1ps
module inv(input A, output Y); not (Y, A); specify (A => Y) = (0.02, 0.03); endspecify endmodule
module xo2(input A, input B, output Y); xor (Y, A, B); specify (A => Y) = (0.07, 0.06); (B => Y) = (0.07, 0.06); endspecify endmodule
module mx2(input A, input B, input S, output Y); assign Y = S ? B : A; specify (A => Y) = 0.06; (B => Y) = 0.06; (S => Y) = 0.08; endspecify endmodule
module fa(input A, input B, input C, output S, output O); xor (S, A, B, C); assign O = A & B | A & C | B & C;
  specify (A, B, C *> S) = (0.11, 0.12); (A, B *> O) = (0.10, 0.10); (C => O) = (0.07, 0.07); endspecify endmodule
module dff(input D, input CK, input RN, output Q); reg q; buf (Q, q); always @(posedge CK or negedge RN) if (!RN) q <= 1'b0; else q <= D;
  specify (CK => Q) = (0.12, 0.13); (RN => Q) = (0.1, 0.1); $setup(D, posedge CK, 0.05); $hold(posedge CK, D, 0.02); endspecify endmodule
"""

def cells(n):
    r = random.Random(7)
    text = [f"  wire rn; inv u0(rst, rn); wire [{n-1}:0] a, l, x, s, d; wire [{n}:0] c; assign c[0] = l[7];"]
    for i in range(n):
        far = lambda: r.randrange(n)
        text.append(f"  xo2 x{i}(a[{far()}], l[{i}], x[{i}]); fa f{i}(a[{i}], l[{far()}], c[{i}], s[{i}], c[{i+1}]);\n"
                    f"  mx2 m{i}(s[{i}], x[{i}], l[{n//2}], d[{i}]); dff a{i}(d[{i}], clk, rn, a[{i}]);\n"
                    + (f"  dff l{i}(l[{i-1}], clk, rn, l[{i}]);" if i else f"  wire t, z; xo2 t0(l[{n-1}], l[{n//2}], t); inv t1(t, z); dff l0(z, clk, rn, l[0]);"))
    return CELLS + HEAD + "\n".join(text) + "\n  assign q = a ^ {l, sel[0]};\nendmodule\n", n

KINDS = dict(cells=cells, ooo=ooo, noc=noc, fir=fir, mem=mem, xbar=xbar, tri=tri, latch=latch, idle=idle, busy=busy, chain=chain, wide=wide, rom=rom, wallace=wallace, func=func, xr=xr, chk=chk)


def source(part, rtl):
    """KIND, SIZE...: the text of module bench, and how many words its checksum reads."""
    more = {"D": rtl} if part[0] == "idle" else {}
    return KINDS[part[0]](*map(int, part[1:]), **more)
